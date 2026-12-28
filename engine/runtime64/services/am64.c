// Applet manager (appletOE), apm, and lm (ported from runtime/services/am.c).
#include "../ipc64.h"
#include "../nvn/redline.h"

#define AM_NO_MESSAGE MAKE_RESULT(128, 3)
#define AM_NO_DATA MAKE_RESULT(128, 2)

// The game's text language (nn::oe::GetDesiredLanguage, set GetLanguageCode): NX_LANGUAGE, default en-US.
const char *nx_language(void) {
    const char *l = ENV("NX_LANGUAGE");
    return l && *l ? l : "en-US";
}

static uint32_t msg_event_r, msg_event_w;
static KEvent *msg_event;
static uint32_t msg_queue[16];
static int msg_count;
static bool preselected_popped;
static volatile uint8_t focus_state = 1;  // GetCurrentFocusState: 1 in focus, 2 out of focus, 3 background (HOME)

static void post_message(uint32_t m) {  // g_klock held
    if (msg_count < (int)(sizeof msg_queue / sizeof *msg_queue)) msg_queue[msg_count++] = m;
    kernel_signal(msg_event);
}

// nxhub took the game to the HOME screen (3) or brought it back (1) (host64.c): what the HOME button does on a
// Switch, so the game pauses itself (and its sound) before nxhub freezes it.
void am_set_focus(int state) {
    os_mutex_lock(&g_klock);
    if (msg_event && focus_state != state) {
        focus_state = (uint8_t)state;
        post_message(15);  // FocusStateChanged
    }
    os_mutex_unlock(&g_klock);
}

static void am_init_once(void) {
    if (msg_event) return;
    msg_event = kernel_create_event_pair(&msg_event_w, &msg_event_r);
    os_mutex_lock(&g_klock);
    post_message(15);  // FocusStateChanged
    os_mutex_unlock(&g_klock);
}

#define UNHANDLED(iface) ((void)(iface), ipc_report_unhandled(s, req))

static void common_state_getter(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = msg_event_r; break;  // GetEventHandle
    case 1:  // ReceiveMessage
        os_mutex_lock(&g_klock);
        if (msg_count) {
            OUT(uint32_t, 0) = msg_queue[0];
            memmove(msg_queue, msg_queue + 1, --msg_count * sizeof(uint32_t));
            if (!msg_count) msg_event->signaled = false;
            resp_size(resp, 4);
        } else {
            resp->result = AM_NO_MESSAGE;
        }
        os_mutex_unlock(&g_klock);
        break;
    case 5: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;   // GetOperationMode: docked
    case 6: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetPerformanceMode: boost
    case 8: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;   // GetBootMode
    case 9: OUT(uint8_t, 0) = focus_state; resp_size(resp, 1); break;  // GetCurrentFocusState
    case 13: case 61: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    case 60: OUT(int32_t, 0) = 1920; OUT(int32_t, 4) = 1080; resp_size(resp, 8); break;  // GetDefaultDisplayResolution
    default: UNHANDLED("ICommonStateGetter");
    }
}

static void self_controller(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: LOG("[am] application requested exit\n"); fflush(stderr); _Exit(0);
    case 9: {  // GetLibraryAppletLaunchableEvent: signalled - the game is in front, applets may start (nn::applet waits
        // on it before its first CreateLibraryApplet: unsignalled, Mario Kart 8 Deluxe's "Create a Mii" hung for good)
        static uint32_t r;
        if (!r) {
            uint32_t w;
            KEvent *e = kernel_create_event_pair(&w, &r);
            os_mutex_lock(&g_klock);
            kernel_signal(e);
            os_mutex_unlock(&g_klock);
        }
        resp->copy_handles[resp->ncopy++] = r;
        break;
    }
    case 40: OUT(uint64_t, 0) = 1; resp_size(resp, 8); break;  // CreateManagedDisplayLayer
    case 69: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    default: UNHANDLED("ISelfController");
    }
}

static void window_controller(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1: OUT(uint64_t, 0) = 0x1234; resp_size(resp, 8); break;  // GetAppletResourceUserId
    default: UNHANDLED("IWindowController");
    }
}

static void generic_ok(Service *s, IpcReq *req, IpcResp *resp) {
    ipc_report_unhandled(s, req);
    resp_size(resp, 0x10);
}

// ------------------------------------------------------------------ IStorage / IStorageAccessor
typedef struct { uint8_t *data; uint32_t size; } AmStorage;

static void storage_accessor(Service *s, IpcReq *req, IpcResp *resp) {
    AmStorage *st = s->state;
    switch (req->cmd) {
    case 0: OUT(int64_t, 0) = st->size; resp_size(resp, 8); break;  // GetSize
    case 10: {  // Write(offset, A)
        int64_t off = IN(int64_t, 0);
        IpcBuf *a = in_buf(req, 0);
        uint32_t n = a->size;
        if ((uint64_t)off + n > st->size) n = st->size - (uint32_t)off;
        memcpy(st->data + off, G2H(a->addr), n);
        break;
    }
    case 11: {  // Read(offset, B)
        int64_t off = IN(int64_t, 0);
        IpcBuf *b = out_buf(req, 0);
        uint32_t n = b->size;
        if ((uint64_t)off + n > st->size) n = st->size - (uint32_t)off;
        memcpy(G2H(b->addr), st->data + off, n);
        break;
    }
    default: ipc_report_unhandled(s, req);
    }
}

static void am_storage(Service *s, IpcReq *req, IpcResp *resp) {
    if (req->cmd == 0) ipc_return_object(resp, service_new("IStorageAccessor", storage_accessor, s->state));
    else ipc_report_unhandled(s, req);
}

static Service *new_am_storage(const void *data, uint32_t size) {
    AmStorage *st = calloc(1, sizeof *st);
    st->data = calloc(1, size);
    st->size = size;
    if (data) memcpy(st->data, data, size);
    return service_new("IStorage", am_storage, st);
}

extern const uint8_t g_user_id[16];

// ------------------------------------------------------------------ library applets (ILibraryAppletCreator)
// The system's own applets (Mii editor, error viewer, user picker, ...) as the console runs them for a game: the game
// creates one, pushes its arguments in IStorages, starts it, waits on the state-changed event and pops the output.
// Here an applet "runs" at Start and is done at once with the answer a player who backs out gives (the Mii editor:
// cancelled; the user picker: the one user) - each kind the first time in the log, the unknown ones also a red line.
// Applet ids as switchbrew / Ryujinx (AppletId).
enum { APPLET_ERROR = 0x0E, APPLET_PLAYER_SELECT = 0x10, APPLET_SOFTWARE_KEYBOARD = 0x11, APPLET_MII_EDIT = 0x12 };
typedef struct {
    uint32_t id, mode;
    Service *in[8], *out[8];
    int nin, nout;
    bool started, done;
    KEvent *state_ev, *out_ev;
    uint32_t state_r, out_r, interactive_r;
} LibApplet;

static void applet_push_out(LibApplet *a, const void *data, uint32_t size) {
    if (a->nout < 8) a->out[a->nout++] = new_am_storage(data, size);
}

static void applet_run(LibApplet *a) {  // Start: the applet's whole session, answered at once
    static uint32_t logged;
    if (a->id < 32 && !(logged & (1u << a->id))) {
        logged |= 1u << a->id;
        LOG("[am] library applet %#x (mode %u, %d input storages): answered as backed out of\n", a->id, a->mode, a->nin);
    }
    switch (a->id) {
    case APPLET_MII_EDIT: {  // AppletOutput (0x100): result 1 = cancel, index -1
        uint8_t o[0x100] = {0};
        *(int32_t *)o = 1;
        *(int32_t *)(o + 4) = -1;
        applet_push_out(a, o, sizeof o);
        break;
    }
    case APPLET_PLAYER_SELECT: {  // UiReturnArg (0x18): result 0, the user
        uint8_t o[0x18] = {0};
        memcpy(o + 8, g_user_id, 16);
        applet_push_out(a, o, sizeof o);
        break;
    }
    case APPLET_SOFTWARE_KEYBOARD: {  // output (0x7D8): result 1 = cancelled, no text
        uint8_t o[0x7D8] = {0};
        *(uint32_t *)o = 1;
        applet_push_out(a, o, sizeof o);
        break;
    }
    case APPLET_ERROR: break;  // (shown and closed: nothing comes back)
    default: {
        char d[48];
        snprintf(d, sizeof d, "applet %#x mode %u", a->id, a->mode);
        redline("library applet not implemented (completes with no output)", "%s", d);
    }
    }
    a->done = true;
    os_mutex_lock(&g_klock);
    kernel_signal(a->state_ev);
    if (a->nout) kernel_signal(a->out_ev);
    os_mutex_unlock(&g_klock);
}

static void applet_accessor(Service *s, IpcReq *req, IpcResp *resp) {
    LibApplet *a = s->state;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = a->state_r; break;  // GetAppletStateChangedEvent
    case 1: OUT(uint8_t, 0) = a->done; resp_size(resp, 1); break;     // IsCompleted
    case 10: if (!a->started) a->started = true, applet_run(a); break;  // Start
    case 20: case 25: break;  // RequestExit / Terminate
    case 30: break;           // GetResult: success
    case 100: case 103: {     // PushInData / PushInteractiveInData (IStorage)
        Service *st = req->in_objs[0];
        if (st && a->nin < 8) st->refs++, a->in[a->nin++] = st;
        break;
    }
    case 101:  // PopOutData -> IStorage
        if (a->nout) {
            ipc_return_object(resp, a->out[0]);
            memmove(a->out, a->out + 1, --a->nout * sizeof *a->out);
            if (!a->nout) {
                os_mutex_lock(&g_klock);
                a->out_ev->signaled = false;
                os_mutex_unlock(&g_klock);
            }
        } else {
            resp->result = AM_NO_DATA;
        }
        break;
    case 104: resp->result = AM_NO_DATA; break;  // PopInteractiveOutData: none
    case 105: resp->copy_handles[resp->ncopy++] = a->out_r; break;          // GetPopOutDataEvent
    case 106: resp->copy_handles[resp->ncopy++] = a->interactive_r; break;  // GetPopInteractiveOutDataEvent
    default: ipc_report_unhandled(s, req);
    }
}

static void library_applet_creator(Service *s, IpcReq *req, IpcResp *resp) {
    switch (req->cmd) {
    case 0: {  // CreateLibraryApplet(applet id, mode) -> ILibraryAppletAccessor
        LibApplet *a = calloc(1, sizeof *a);
        a->id = IN(uint32_t, 0);
        a->mode = IN(uint32_t, 4);
        uint32_t w;
        a->state_ev = kernel_create_event_pair(&w, &a->state_r);
        a->out_ev = kernel_create_event_pair(&w, &a->out_r);
        a->interactive_r = new_event_handle();
        ipc_return_object(resp, service_new("ILibraryAppletAccessor", applet_accessor, a));
        break;
    }
    case 10: {  // CreateStorage(size) -> IStorage
        int64_t size = IN(int64_t, 0);
        ipc_return_object(resp, new_am_storage(NULL, size > 0 && size < (1 << 26) ? (uint32_t)size : 0));
        break;
    }
    case 11: {  // CreateTransferMemoryStorage(writable, size, transfer memory): a copy-less storage over the game's memory
        // (the storage holds its own copy here: what the applet writes back is not seen - none of the HLE ones do)
        int64_t size = IN(int64_t, 8);
        ipc_report_unhandled(s, req);
        ipc_return_object(resp, new_am_storage(NULL, size > 0 && size < (1 << 26) ? (uint32_t)size : 0));
        break;
    }
    default: ipc_report_unhandled(s, req);
    }
}

static void application_functions(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1:  // PopLaunchParameter(kind)
        if (IN(uint32_t, 0) == 2 && !preselected_popped) {  // PreselectedUser
            uint8_t p[0x88] = {0};
            *(uint32_t *)p = 0xC79497CA;
            *(uint32_t *)(p + 4) = 1;
            memcpy(p + 8, g_user_id, 16);
            preselected_popped = true;
            ipc_return_object(resp, new_am_storage(p, sizeof p));
        } else {
            resp->result = AM_NO_DATA;
        }
        break;
    case 20: OUT(uint64_t, 0) = 0; resp_size(resp, 8); break;  // EnsureSaveData
    case 21: {  // GetDesiredLanguage
        if (getenv("NX_LOG_LANG")) LOG("[am] GetDesiredLanguage -> %s\n", nx_language());
        char lang[8] = {0};
        snprintf(lang, sizeof lang, "%s", nx_language());
        memcpy(resp->data, lang, 8);
        resp_size(resp, 8);
        break;
    }
    case 22: break;  // SetTerminateResult
    case 23:  // GetDisplayVersion: control.nacp's (the update's), from the generated modules.c
        memset(resp->data, 0, 0x10);
        strncpy((char *)resp->data, g_game_display_version, 0xF);
        resp_size(resp, 0x10);
        break;
    case 40: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // NotifyRunning
    // CreateCacheStorage(index, size, journal size) -> (target media, required size): made, on the console's own
    // storage (1), nothing more needed. The cache save itself is the host folder fs64.c mounts for type 5 (totk).
    // The zeroed answer said "no media" (0)
    case 27: OUT(uint8_t, 0) = 1; OUT(uint64_t, 8) = 0; resp_size(resp, 0x10); break;
    case 123: OUT(int32_t, 0) = -1; resp_size(resp, 4); break;  // GetPreviousProgramIndex: none (launched directly)
    // (210: an event nn::oe::GetOperationMode polls before it asks the mode again - totk's SDK. Without a handle its
    // TryWait gets InvalidHandle, which it retries for good)
    case 130: case 140: case 210: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    default: UNHANDLED("IApplicationFunctions");
    }
}

// IApplicationProxy 60 (Switch 2): nn::oe::GetCurrentGraphicsScale's cmd 10 answers 10, 20 or 30 (anything else is
// an UnexpectedDefault abort). 30, the highest: at eden-nx2's 10 Fortune's Weave renders its 3D at 960x540 (the
// player: too pixelated). NX_GRAPHICS_SCALE=10|20|30 overrides.
static void graphics_scale_controller(Service *s, IpcReq *req, IpcResp *resp) {
    if (req->cmd == 10) {
        const char *e = getenv("NX_GRAPHICS_SCALE");
        int v = e ? atoi(e) : 10;
        OUT(uint32_t, 0) = v == 20 || v == 30 ? (uint32_t)v : 10;
        resp_size(resp, 4);
        return;
    }
    generic_ok(s, req, resp);
}

static void application_proxy(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static const struct { int cmd; const char *name; ServiceHandler h; } subs[] = {
        {40, "nx2:IApplicationProxy40", generic_ok},  // (Switch 2 getters: what they are is not known yet)
        {60, "nx2:IGraphicsScaleController", graphics_scale_controller},
        {0, "ICommonStateGetter", common_state_getter},
        {1, "ISelfController", self_controller},
        {2, "IWindowController", window_controller},
        {3, "IAudioController", generic_ok},
        {4, "IDisplayController", generic_ok},
        {10, "IProcessWindingController", generic_ok},
        {11, "ILibraryAppletCreator", library_applet_creator},
        {20, "IApplicationFunctions", application_functions},
        {1000, "IDebugFunctions", generic_ok},
    };
    for (unsigned i = 0; i < sizeof subs / sizeof *subs; i++)
        if (subs[i].cmd == (int)req->cmd) {
            ipc_return_object(resp, service_new(subs[i].name, subs[i].h, NULL));
            return;
        }
    UNHANDLED("IApplicationProxy");
}

SERVICE("appletOE", applet_oe) {
    (void)s;
    am_init_once();
    if (req->cmd == 0 || req->cmd == 10)  // (10: Switch 2's OpenApplicationProxy)
        ipc_return_object(resp, service_new("IApplicationProxy", application_proxy, NULL));
    else UNHANDLED("appletOE");
}

// appletAE: the proxies of the other applet kinds (library applet, overlay, system application). They share the
// application proxy's sub-interfaces (the same state getter, self controller, ...); cmd 20 is the library applet's
// ILibraryAppletSelfAccessor, which an application never has (accepted, nothing to read).
static void library_proxy(Service *s, IpcReq *req, IpcResp *resp) {
    if (req->cmd == 20) ipc_return_object(resp, service_new("ILibraryAppletSelfAccessor", generic_ok, NULL));
    else application_proxy(s, req, resp);
}

SERVICE("appletAE", applet_ae) {
    (void)s;
    am_init_once();
    switch (req->cmd) {
    case 100: case 350:  // OpenSystemAppletProxy / OpenSystemApplicationProxy
        ipc_return_object(resp, service_new("IApplicationProxy", application_proxy, NULL));
        break;
    case 200: case 201: case 300:  // OpenLibraryAppletProxy(Old) / OpenOverlayAppletProxy
        ipc_return_object(resp, service_new("ILibraryAppletProxy", library_proxy, NULL));
        break;
    default: UNHANDLED("appletAE");
    }
}

// ------------------------------------------------------------------ apm
static void apm_session(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 1) { OUT(uint32_t, 0) = 0x92220008; resp_size(resp, 4); }  // GetPerformanceConfiguration
}

SERVICE("apm", apm) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("apm:ISession", apm_session, NULL));
    else if (req->cmd == 1) { OUT(uint32_t, 0) = 1; resp_size(resp, 4); }
}

// ------------------------------------------------------------------ lm (guest log output)
static void lm_logger(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s; (void)resp;
    if (req->cmd != 0) return;
    IpcBuf *b = in_buf(req, 0);
    if (!b || !b->size) return;
    // Log packets are TLV chunks after a 0x18-byte header; print the string chunks.
    const uint8_t *p = G2H(b->addr), *end = p + b->size;
    p += 0x18;
    char line[1024];
    int n = 0;
    while (p + 2 <= end) {
        uint8_t key = p[0], len = p[1];
        p += 2;
        if (p + len > end) break;
        if (key == 2 || key == 4 || key == 5 || key == 6 || key == 7) {  // message, file, function, module, thread
            n += snprintf(line + n, sizeof line - n, "%s%.*s", n ? " | " : "", len, (const char *)p);
            if (n >= (int)sizeof line) break;
        }
        p += len;
    }
    if (n) LOG("[lm] %s\n", line);
}

SERVICE("lm", lm) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("lm:ILogger", lm_logger, NULL));
}
