// acc:u0, hid, set / set:sys, pctl, aoc:u (ported from runtime/services/{acc,hid_set,misc}.c).
#include "../ipc64.h"

const char *nx_language(void);

// ------------------------------------------------------------------ acc:u0 (one local user)
const uint8_t g_user_id[16] = {0x54, 0x6f, 0x61, 0x64, 0x52, 0x65, 0x63, 0x6f, 0x01, 0, 0, 0, 0, 0, 0, 0x01};

static void write_uid_list(IpcReq *req) {
    IpcBuf *c = out_buf(req, 0);
    if (!c) return;
    memset(G2H(c->addr), 0, c->size);
    if (c->size >= 16) memcpy(G2H(c->addr), g_user_id, 16);
}

// The user's profile image: a real console always has one (a 256x256 JPEG), and games decode it without checking
// (Labo: Lp::Sys::SimpleAccountMgr keeps the decoded texture and the boot uses it). A solid colour, encoded here:
// every 8x8 block is its DC term only (quantizer 1), so the Huffman tables hold just the symbols used.
typedef struct { uint8_t *p; uint32_t n, acc, bits; } BitW;
static void put_bits(BitW *w, uint32_t v, int n) {
    while (n--) {
        w->acc = (w->acc << 1) | ((v >> n) & 1);
        if (++w->bits == 8) {
            w->p[w->n++] = (uint8_t)w->acc;
            if ((uint8_t)w->acc == 0xFF) w->p[w->n++] = 0;  // byte stuffing
            w->acc = w->bits = 0;
        }
    }
}
static int dc_cat(int v) { int c = 0; for (v = v < 0 ? -v : v; v; v >>= 1) c++; return c; }

static uint32_t profile_jpeg(uint8_t *out) {  // returns the size (about 1.6 KB)
    static const uint8_t rgb[3] = {255, 170, 60};
    double r = rgb[0], g = rgb[1], b = rgb[2];
    int ycc[3] = {(int)(0.299 * r + 0.587 * g + 0.114 * b + 0.5), (int)(128 - 0.168736 * r - 0.331264 * g + 0.5 * b + 0.5),
                  (int)(128 + 0.5 * r - 0.418688 * g - 0.081312 * b + 0.5)};
    int dc[3], cat[3];
    uint8_t syms[4] = {0};  // DC table: category 0 plus each component's first category, 3-bit codes
    int nsym = 1;
    for (int i = 0; i < 3; i++) {
        dc[i] = 8 * (ycc[i] - 128);
        cat[i] = dc_cat(dc[i]);
        int k = 0;
        while (k < nsym && syms[k] != cat[i]) k++;
        if (k == nsym) syms[nsym++] = (uint8_t)cat[i];
    }
    uint32_t n = 0;
    static const uint8_t head[] = {0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
    memcpy(out, head, sizeof head); n = sizeof head;
    out[n++] = 0xFF; out[n++] = 0xDB; out[n++] = 0; out[n++] = 67; out[n++] = 0;  // DQT 0: all 1
    memset(out + n, 1, 64); n += 64;
    static const uint8_t sof[] = {0xFF, 0xC0, 0, 17, 8, 1, 0, 1, 0, 3, 1, 0x11, 0, 2, 0x11, 0, 3, 0x11, 0};  // 256x256
    memcpy(out + n, sof, sizeof sof); n += sizeof sof;
    out[n++] = 0xFF; out[n++] = 0xC4; out[n++] = 0; out[n++] = (uint8_t)(2 + 17 + nsym + 17 + 1);
    out[n++] = 0x00;  // DC table 0
    for (int l = 1; l <= 16; l++) out[n++] = l == 3 ? (uint8_t)nsym : 0;
    for (int k = 0; k < nsym; k++) out[n++] = syms[k];
    out[n++] = 0x10;  // AC table 0: EOB only, code "0"
    for (int l = 1; l <= 16; l++) out[n++] = l == 1 ? 1 : 0;
    out[n++] = 0x00;
    static const uint8_t sos[] = {0xFF, 0xDA, 0, 12, 3, 1, 0, 2, 0, 3, 0, 0, 63, 0};
    memcpy(out + n, sos, sizeof sos); n += sizeof sos;
    BitW w = {out, n, 0, 0};
    for (int mcu = 0; mcu < 32 * 32; mcu++)
        for (int i = 0; i < 3; i++) {
            int c = mcu ? 0 : cat[i], k = 0;
            while (syms[k] != c) k++;
            put_bits(&w, (uint32_t)k, 3);
            if (c) put_bits(&w, (uint32_t)(dc[i] < 0 ? dc[i] + (1 << c) - 1 : dc[i]), c);
            put_bits(&w, 0, 1);  // EOB
        }
    while (w.bits) put_bits(&w, 1, 1);
    n = w.n;
    out[n++] = 0xFF; out[n++] = 0xD9;
    return n;
}

static void profile(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 1: {  // Get / GetBase -> ProfileBase {uid, u64 timestamp, nickname[0x21]}
        memset(resp->data, 0, 0x38);
        memcpy(resp->data, g_user_id, 16);
        *(uint64_t *)(resp->data + 16) = 1600000000;
        const char *name = os_player_name();
        snprintf((char *)resp->data + 24, 0x21, "%s", name ? name : "Toad");
        resp_size(resp, 0x38);
        if (req->cmd == 0 && out_buf(req, 0)) memset(G2H(out_buf(req, 0)->addr), 0, out_buf(req, 0)->size);
        break;
    }
    case 10: case 11: {  // GetImageSize / LoadImage(B buffer) -> u32 size
        static uint8_t jpeg[4096];
        static uint32_t size;
        if (!size) size = profile_jpeg(jpeg);
        IpcBuf *b = req->cmd == 11 ? out_buf(req, 0) : NULL;
        uint32_t len = size;
        if (b) {
            if (len > b->size) len = (uint32_t)b->size;
            memcpy(G2H(b->addr), jpeg, len);
        }
        OUT(uint32_t, 0) = len;
        resp_size(resp, 4);
        break;
    }
    default: ipc_report_unhandled(s, req);
    }
}

static void manager(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: break;  // CheckAvailability
    case 1: OUT(uint64_t, 0) = 0x1234567890abcdefull; resp_size(resp, 8); break;  // GetAccountId
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

SERVICE("acc:u0", acc_u0) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(int32_t, 0) = 1; resp_size(resp, 4); break;  // GetUserCount
    case 1: OUT(uint8_t, 0) = !memcmp(req->data, g_user_id, 16); resp_size(resp, 1); break;  // GetUserExistence
    case 2: case 3: case 141: write_uid_list(req); break;  // ListAllUsers / ListOpenUsers / ListQualifiedUsers
    case 4: case 51: memcpy(resp->data, g_user_id, 16); resp_size(resp, 16); break;  // GetLastOpenedUser
    case 5: ipc_return_object(resp, service_new("IProfile", profile, NULL)); break;
    case 50: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 100: case 140: break;  // InitializeApplicationInfo
    case 101: ipc_return_object(resp, service_new("IManagerForApplication", manager, NULL)); break;
    case 150: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsUserAccountSwitchLocked
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

// acc:u1 (the same interface plus the account-switch queries), acc:aa / acc:su (administrator / system): the one local
// user answers them all the same way.
SERVICE("acc:u1", acc_u1) { acc_u0(s, req, resp); }
SERVICE("acc:aa", acc_aa) { acc_u0(s, req, resp); }
SERVICE("acc:su", acc_su) { acc_u0(s, req, resp); }

// ------------------------------------------------------------------ hid (shared memory; input comes later)
KSharedMem *g_hid_shmem;
static uint32_t hid_shmem_handle;

static void applet_resource(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) {  // GetSharedMemoryHandle
        if (!g_hid_shmem) g_hid_shmem = kernel_create_shared_memory(0x40000, NULL, &hid_shmem_handle);
        resp->copy_handles[resp->ncopy++] = hid_shmem_handle;
    }
}

void input_vibrate(uint32_t handle, const float *v);  // (hle/input64.c)
SERVICE("hid", hid) {
    (void)s;
    switch (req->cmd) {
    case 0: ipc_return_object(resp, service_new("IAppletResource", applet_resource, NULL)); break;
    case 40: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    case 106: {  // AcquireNpadStyleSetUpdateEventHandle: signalled from the start, as Ryujinx does - the controllers
                 // are connected already, and a game that waits for it before looking (Super Mario Party) would not
        uint32_t w, r;
        KEvent *e = kernel_create_event_pair(&w, &r);
        os_mutex_lock(&g_klock);
        kernel_signal(e);
        os_mutex_unlock(&g_klock);
        resp->copy_handles[resp->ncopy++] = r;
        break;
    }
    case 101: OUT(uint32_t, 0) = 0x1F; resp_size(resp, 4); break;  // GetSupportedNpadStyleSet
    case 121: OUT(int64_t, 0) = 0; resp_size(resp, 8); break;      // GetNpadJoyHoldType
    case 129: OUT(int64_t, 0) = 0; resp_size(resp, 8); break;      // GetNpadHandheldActivationMode
    case 201: input_vibrate(IN(uint32_t, 0), &IN(float, 4)); break;  // SendVibrationValue
    case 205: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;        // IsVibrationPermitted
    case 206: {  // SendVibrationValues(handles, values): what the SDK's vibration nodes send
        IpcBuf *h = in_buf(req, 0), *v = in_buf(req, 1);
        for (uint64_t i = 0; h && v && i < h->size / 4 && i < v->size / 16; i++)
            input_vibrate(LD32(h->addr + 4 * i), (const float *)G2H(v->addr + 16 * i));
        break;
    }
    case 202: case 203: case 207: case 208: case 209: break;  // (the rest of vibration)
    case 200: memset(resp->data, 0, 0x10); OUT(uint32_t, 0) = 1; resp_size(resp, 0x10); break;
    default: break;  // Activate* / Set*: accept
    }
}

SERVICE("hid:sys", hid_sys) { (void)s; (void)req; resp_size(resp, 0x10); }

// ------------------------------------------------------------------ settings
static const char *const languages[] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl",
                                         "pt", "ru", "zh-TW", "en-GB", "fr-CA", "es-419", "zh-Hans",
                                         "zh-Hant", "pt-BR"};
#define NLANG 18

static uint64_t lang_code(const char *s) {
    uint64_t v = 0;
    memcpy(&v, s, strlen(s) < 8 ? strlen(s) : 8);
    return v;
}

static void language_list(IpcReq *req, IpcResp *resp, int max) {
    IpcBuf *b = out_buf(req, 0);
    int n = 0;
    if (b) {
        uint64_t *out = G2H(b->addr);
        for (; n < max && n < NLANG && (uint32_t)(n + 1) * 8 <= b->size; n++) out[n] = lang_code(languages[n]);
    }
    OUT(int32_t, 0) = n;
    resp_size(resp, 4);
}

SERVICE("set", set) {
    (void)s;
    {   // (NX_LOG_LANG=1) which language / region queries the game makes
        static int on = -1, n;
        if (on < 0) on = getenv("NX_LOG_LANG") != NULL;
        if (on && n++ < 40) LOG("[set] cmd %u (language %s)\n", (unsigned)req->cmd, nx_language());
    }
    switch (req->cmd) {
    case 0: OUT(uint64_t, 0) = lang_code(nx_language()); resp_size(resp, 8); break;  // GetLanguageCode
    case 1: language_list(req, resp, 15); break;  // GetAvailableLanguageCodes
    case 2: {                                     // MakeLanguageCode
        uint32_t i = IN(uint32_t, 0);
        OUT(uint64_t, 0) = i < NLANG ? lang_code(languages[i]) : 0;
        resp_size(resp, 8);
        break;
    }
    case 3: OUT(int32_t, 0) = 15; resp_size(resp, 4); break;
    case 4: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetRegionCode: USA
    case 5: language_list(req, resp, NLANG); break;
    case 6: OUT(int32_t, 0) = NLANG; resp_size(resp, 4); break;
    case 8: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // GetQuestFlag
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

SERVICE("set:sys", set_sys) {
    (void)s;
    switch (req->cmd) {
    case 3: case 4: {  // GetFirmwareVersion(2) -> B buffer 0x100
        IpcBuf *b = out_buf(req, 0);
        if (b) {
            uint8_t *v = G2H(b->addr);
            memset(v, 0, 0x100);
            v[0] = 5; v[1] = 1; v[2] = 0; v[4] = 5; v[5] = 1; v[6] = 0;  // 5.1.0 (the game's SDK is 4.4.1)
            strcpy((char *)v + 0x68, "5.1.0");
            strcpy((char *)v + 0x80, "5.1.0-1.0");
        }
        break;
    }
    case 23: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetColorSetId: dark
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

// ------------------------------------------------------------------ pctl (no restrictions)
static void pctl_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1031: case 1035: case 1018: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 1032: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}
static void pctl_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0 || req->cmd == 1) ipc_return_object(resp, service_new("IParentalControlService", pctl_service, NULL));
}
SERVICE("pctl", pctl) { pctl_root(s, req, resp); }
SERVICE("pctl:s", pctl_s) { pctl_root(s, req, resp); }
SERVICE("pctl:a", pctl_a) { pctl_root(s, req, resp); }
SERVICE("pctl:r", pctl_r) { pctl_root(s, req, resp); }

// ------------------------------------------------------------------ aoc:u
// The game's add-ons: the folders of <game>/dlc, each named after its title id (tools/unpack/nxunpack.py). A game knows
// them by their place after its own id, and opens them through fsp-srv
typedef struct { uint64_t base; uint32_t n, index[2000]; } AddOns;

static void add_on(const char *name, bool is_dir, uint64_t size, void *arg) {
    (void)size;
    AddOns *a = arg;
    uint64_t index = strtoull(name, NULL, 16) - a->base;
    if (is_dir && index - 1 < 2000 && a->n < 2000) a->index[a->n++] = (uint32_t)index;
}

static int by_index(const void *a, const void *b) {
    return (*(const uint32_t *)a > *(const uint32_t *)b) - (*(const uint32_t *)a < *(const uint32_t *)b);
}

SERVICE("aoc:u", aoc_u) {
    extern uint64_t g_program_id;
    extern const char *g_game_root;
    char dir[1100];
    AddOns found = {.base = (g_program_id & ~0x1fffull) + 0x1000};
    snprintf(dir, sizeof dir, "%s/dlc", g_game_root);
    switch (req->cmd) {
    case 2:  // CountAddOnContent
        os_dir_each(dir, add_on, &found);
        OUT(uint32_t, 0) = found.n;
        resp_size(resp, 4);
        break;
    case 3: {  // ListAddOnContent(offset, count) -> their indices, how many
        os_dir_each(dir, add_on, &found);
        qsort(found.index, found.n, 4, by_index);
        uint32_t from = IN(uint32_t, 0), count = IN(uint32_t, 4), n = 0;
        IpcBuf *b = out_buf(req, 0);
        for (; b && n < count && from + n < found.n && (n + 1) * 4 <= b->size; n++) ((uint32_t *)G2H(b->addr))[n] = found.index[from + n];
        OUT(uint32_t, 0) = n;
        resp_size(resp, 4);
        break;
    }
    case 5: OUT(uint64_t, 0) = found.base; resp_size(resp, 8); break;  // GetAddOnContentBaseId
    case 7: break;  // PrepareAddOnContent: always there
    // GetAddOnContentListChangedEvent, ...WithProcessId (9.0.0+: answered with no handle, Chicken Run's AddOnContent
    // thread spun in WaitSystemEvent on handle 0 - most of a core)
    case 8: case 10: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

// ------------------------------------------------------------------ nfp:user (amiibo: no NFC device)
static void nfp_user(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 1: break;  // Initialize / Finalize
    case 2: OUT(int32_t, 0) = 0; resp_size(resp, 4); break;  // ListDevices: none
    case 17: case 18: case 23: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;  // events
    case 19: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetState: initialized
    case 20: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetDeviceState: none
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}
SERVICE("nfp:user", nfp_user_root) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("nfp:IUser", nfp_user, NULL));  // CreateUserInterface
}

// ------------------------------------------------------------------ prepo (play reports: accepted, dropped)
static void prepo_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s; (void)req;
    resp_size(resp, 0x10);
}
SERVICE("prepo:u", prepo_u) { prepo_root(s, req, resp); }
SERVICE("prepo:a", prepo_a) { prepo_root(s, req, resp); }
SERVICE("prepo:s", prepo_s) { prepo_root(s, req, resp); }
