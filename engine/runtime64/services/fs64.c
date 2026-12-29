// fsp-srv: RomFS as a raw storage image (extracted/romfs.bin), save data and SD card backed by host directories.
// Ported from runtime/services/fs.c (without the randomizer overlay), on os.h's file functions.
#include "../ipc64.h"
#include "../waits64.h"

#define FS_PATH_NOT_FOUND MAKE_RESULT(2, 1)
#define FS_PATH_EXISTS MAKE_RESULT(2, 2)
#define FS_NOT_EMPTY MAKE_RESULT(2, 8)

const char *g_game_root = "extracted";  // (main32.c sets it)
static const char *save_dir(void) {
    const char *d = ENV("NX_SAVE_DIR");
    return d && *d ? d : g_game_save_dir;
}

static bool pread_all(OsFile h, void *dst, uint32_t n, uint64_t off, uint32_t *got) {
    uint64_t t0 = os_now_ns();
    int64_t r = os_file_pread(h, dst, n, off);
    nx_wait_add(NXW_FILE_READ, os_now_ns() - t0);
    atomic_fetch_add_explicit(&nx_file_read_bytes, r > 0 ? (uint64_t)r : 0, memory_order_relaxed);
    *got = r > 0 ? (uint32_t)r : 0;
    return r >= 0;
}

// ------------------------------------------------------------------ RomFS file index (offset -> path, for logs)
typedef struct { uint64_t off, size; char *path; } RomFile;
static RomFile *rom_files;
static int rom_nfiles;
static OsFile romfs_h = OS_FILE_NONE;
static uint64_t romfs_size;

static int rom_cmp(const void *a, const void *b) {
    const RomFile *x = a, *y = b;
    return x->off < y->off ? -1 : x->off > y->off;
}

static void rom_dir_path(const uint8_t *dmeta, uint32_t dsize, uint32_t dir, char *out, size_t cap) {
    char parts[16][256];
    int n = 0;
    while (dir != 0 && dir < dsize && n < 16) {  // root (offset 0) has an empty name
        uint32_t parent, namelen;
        memcpy(&parent, dmeta + dir, 4);
        memcpy(&namelen, dmeta + dir + 0x14, 4);
        if (namelen > 255) namelen = 255;
        memcpy(parts[n], dmeta + dir + 0x18, namelen);
        parts[n][namelen] = 0;
        n++;
        dir = parent;
    }
    out[0] = 0;
    for (int i = n - 1; i >= 0; i--) {
        strncat(out, parts[i], cap - strlen(out) - 1);
        strncat(out, "/", cap - strlen(out) - 1);
    }
}

static void rom_index(OsFile h) {
    uint64_t hd[10];
    uint32_t got;
    if (!pread_all(h, hd, sizeof hd, 0, &got) || got != sizeof hd) return;
    // header: size, dir hash (off, size), dir meta (off, size), file hash (off, size), file meta (off, size), data off
    uint64_t doff = hd[3], dsz = hd[4], foff = hd[7], fsz = hd[8], data_off = hd[9];
    uint8_t *dmeta = malloc(dsz), *fmeta = malloc(fsz);
    pread_all(h, dmeta, (uint32_t)dsz, doff, &got);
    pread_all(h, fmeta, (uint32_t)fsz, foff, &got);
    int cap = 4096;
    rom_files = malloc(sizeof(RomFile) * cap);
    for (uint64_t o = 0; o + 0x20 <= fsz;) {
        uint32_t parent, namelen;
        uint64_t data, size;
        memcpy(&parent, fmeta + o, 4);
        memcpy(&data, fmeta + o + 8, 8);
        memcpy(&size, fmeta + o + 0x10, 8);
        memcpy(&namelen, fmeta + o + 0x1C, 4);
        char dir[1024];
        rom_dir_path(dmeta, (uint32_t)dsz, parent, dir, sizeof dir);
        uint32_t nl = namelen > 255 ? 255 : namelen;
        if (rom_nfiles == cap) { cap *= 2; rom_files = realloc(rom_files, sizeof(RomFile) * cap); }
        char *path = malloc(strlen(dir) + nl + 1);
        strcpy(path, dir);
        memcpy(path + strlen(dir), fmeta + o + 0x20, nl);
        path[strlen(dir) + nl] = 0;
        rom_files[rom_nfiles++] = (RomFile){data_off + data, size, path};
        o += 0x20 + ((namelen + 3) & ~3u);
    }
    qsort(rom_files, rom_nfiles, sizeof *rom_files, rom_cmp);
    free(dmeta);
    free(fmeta);
    LOG("[fs] romfs index: %d files\n", rom_nfiles);
}

static const char *romfs_file_at(uint64_t off) {
    int lo = 0, hi = rom_nfiles - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (off < rom_files[mid].off) hi = mid - 1;
        else if (off >= rom_files[mid].off + rom_files[mid].size) lo = mid + 1;
        else return rom_files[mid].path;
    }
    return NULL;
}

// ------------------------------------------------------------------ the start's reads, read ahead
// A game's first seconds read hundreds of MB here in small scattered pieces (Ocarina of Time: 350 MB before its first
// movie, ~10 s on a hard disk, a black screen). The ranges of the last run's start are kept in the working folder; the next
// run reads them in file order on a thread of its own from the first moment of main(), beside the loader and the window:
// the seeks go, and the game's reads find the OS's cache warm. NX_ROMFS_PREFETCH=0: off.
#define HOT_FILE "romfs_hot.bin"
#define HOT_MAX 32768
#define HOT_BYTES (448ull << 20)
typedef struct { uint64_t off, size; } HotRange;
static HotRange hot_list[HOT_MAX];
static uint32_t hot_n;
static uint64_t hot_bytes;
static bool hot_saved;

static void hot_note(uint64_t off, uint64_t size) {
    if (__atomic_load_n(&hot_saved, __ATOMIC_RELAXED)) return;
    uint32_t i = __atomic_fetch_add(&hot_n, 1, __ATOMIC_RELAXED);
    if (i < HOT_MAX) hot_list[i] = (HotRange){off, size};
    uint64_t b = __atomic_add_fetch(&hot_bytes, size, __ATOMIC_RELAXED);
    if ((i + 1 >= HOT_MAX || b >= HOT_BYTES) && !__atomic_exchange_n(&hot_saved, true, __ATOMIC_RELAXED)) {
        FILE *f = fopen(HOT_FILE, "wb");
        if (f) {
            fwrite(hot_list, sizeof(HotRange), i + 1 < HOT_MAX ? i + 1 : HOT_MAX, f);
            fclose(f);
        }
    }
}

static int hot_cmp(const void *a, const void *b) {
    uint64_t x = ((const HotRange *)a)->off, y = ((const HotRange *)b)->off;
    return x < y ? -1 : x > y;
}

static void hot_thread(void *arg) {
    (void)arg;
    char path[1024];
    snprintf(path, sizeof path, "%s/romfs.bin", g_game_root);
    FILE *f = fopen(HOT_FILE, "rb");
    OsFile h = os_file_open(path, OS_OPEN_READ);
    HotRange *r = malloc(sizeof(HotRange) * HOT_MAX);
    uint8_t *buf = malloc(4u << 20);
    if (f && h != OS_FILE_NONE && r && buf) {
        size_t n = fread(r, sizeof(HotRange), HOT_MAX, f), m = 0;
        qsort(r, n, sizeof(HotRange), hot_cmp);
        for (size_t i = 0; i < n; i++) {  // (a small gap costs less than a seek)
            if (m && r[i].off <= r[m - 1].off + r[m - 1].size + (1u << 20)) {
                uint64_t e = r[i].off + r[i].size;
                if (e > r[m - 1].off + r[m - 1].size) r[m - 1].size = e - r[m - 1].off;
            } else r[m++] = r[i];
        }
        uint64_t t0 = os_now_ns(), total = 0;
        for (size_t i = 0; i < m; i++)
            for (uint64_t o = 0; o < r[i].size;) {
                uint64_t c = r[i].size - o < (4u << 20) ? r[i].size - o : 4u << 20;
                int64_t got = os_file_pread(h, buf, c, r[i].off + o);
                if (got <= 0) break;
                o += (uint64_t)got, total += (uint64_t)got;
            }
        LOG("[boot] (beside the window) romfs read ahead: %llu MB in %zu spans, %.0f ms\n", (unsigned long long)(total >> 20), m,
            (os_now_ns() - t0) / 1e6);
    }
    if (f) fclose(f);
    if (h != OS_FILE_NONE) os_file_close(h);
    free(r);
    free(buf);
}

void fs_prefetch_start(void) {
    const char *e = getenv("NX_ROMFS_PREFETCH");
    if (e && !atoi(e)) return;
    FILE *f = fopen(HOT_FILE, "rb");
    if (!f) return;
    fclose(f);
    os_thread_create(hot_thread, NULL, 256 << 10);
}

// ------------------------------------------------------------------ IStorage (raw RomFS image)
static void storage(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: {  // Read(offset, size) -> B buffer
        uint64_t off = IN(uint64_t, 0), size = IN(uint64_t, 8);
        IpcBuf *b = out_buf(req, 0);
        if (!b) { resp->result = MAKE_RESULT(2, 6001); break; }
        if (size > b->size) size = b->size;
        kernel_commit(b->addr, (uint32_t)size);
        uint32_t got = 0;
        if (!pread_all(romfs_h, G2H(b->addr), (uint32_t)size, off, &got))
            LOG("[fs] romfs read failed at %llx\n", (unsigned long long)off);
        if (got < size) memset((uint8_t *)G2H(b->addr) + got, 0, (size_t)size - got);
        hot_note(off, size);
        const char *path = romfs_file_at(off);
        static const char *last;
        if (path && path != last) {
            last = path;
            if (ENV("NX_LOG_FILES")) {  // (reads start on an aligned offset, often in the file before the one wanted: all it covers)
                LOG("[fs] read %llx + %llx: %s\n", (unsigned long long)off, (unsigned long long)size, path);
                for (int i = 0; i < rom_nfiles; i++)
                    if (rom_files[i].off > off && rom_files[i].off < off + size && size <= (1u << 20)) LOG("[fs]   also %s\n", rom_files[i].path);
            }
        }
        static uint64_t reads, bytes;
        reads++;
        bytes += size;
        if ((reads & (reads - 1)) == 0) LOG("[fs] romfs reads: %llu (%llu KB)\n", (unsigned long long)reads,
                                            (unsigned long long)(bytes >> 10));
        break;
    }
    case 4: OUT(uint64_t, 0) = romfs_size; resp_size(resp, 8); break;  // GetSize
    default: ipc_report_unhandled(s, req);
    }
}

static Service *open_romfs_storage(void) {
    if (romfs_h == OS_FILE_NONE) {
        char path[1024];
        snprintf(path, sizeof path, "%s/romfs.bin", g_game_root);
        romfs_h = os_file_open(path, OS_OPEN_READ);
        if (romfs_h == OS_FILE_NONE) FATAL("cannot open %s (the raw RomFS image of the game)\n", path);
        romfs_size = os_file_size(romfs_h);
        rom_index(romfs_h);
    }
    return service_new("IStorage(romfs)", storage, NULL);
}

// ------------------------------------------------------------------ system data archives
// data/sysdata/<title id>.romfs (next to data/<title>; tools/unpack/fwsysdata.py extracts them from the user's
// firmware), or a game's add-on, served as a plain IStorage of its own file
typedef struct { OsFile h; uint64_t size; } SysData;

static void sysdata_storage(Service *s, IpcReq *req, IpcResp *resp) {
    SysData *d = s->state;
    switch (req->cmd) {
    case 0: {  // Read(offset, size) -> B buffer
        uint64_t off = IN(uint64_t, 0), size = IN(uint64_t, 8);
        IpcBuf *b = out_buf(req, 0);
        if (!b) { resp->result = MAKE_RESULT(2, 6001); break; }
        if (size > b->size) size = b->size;
        kernel_commit(b->addr, (uint32_t)size);
        uint32_t got = 0;
        pread_all(d->h, G2H(b->addr), (uint32_t)size, off, &got);
        if (got < size) memset((uint8_t *)G2H(b->addr) + got, 0, (size_t)size - got);
        break;
    }
    case 4: OUT(uint64_t, 0) = d->size; resp_size(resp, 8); break;  // GetSize
    default: ipc_report_unhandled(s, req);
    }
}

static Service *open_sysdata_storage(uint64_t id) {
    char path[1100];
    snprintf(path, sizeof path, "%s/../sysdata/%016llX.romfs", g_game_root, (unsigned long long)id);
    OsFile h = os_file_open(path, OS_OPEN_READ);
    if (h == OS_FILE_NONE) {  // one of the game's add-ons (aoc:u)
        snprintf(path, sizeof path, "%s/dlc/%016llx/romfs.bin", g_game_root, (unsigned long long)id);
        h = os_file_open(path, OS_OPEN_READ);
    }
    if (h == OS_FILE_NONE) return NULL;
    SysData *d = calloc(1, sizeof *d);
    d->h = h;
    d->size = os_file_size(h);
    LOG("[fs] system data %016llX: %s (%llu bytes)\n", (unsigned long long)id, path, (unsigned long long)d->size);
    return service_new("IStorage(sysdata)", sysdata_storage, d);
}

// ------------------------------------------------------------------ host-directory filesystem
typedef struct { char root[1024]; } HostFs;
typedef struct { OsFile h; char path[1100]; } HostFile;
typedef struct { char path[1100]; int mode; int pos; } HostDir;

static const char *in_path(IpcReq *req, int i) {
    if (i < req->nx) return G2H(req->x[i].addr);
    if (i < req->na) return G2H(req->a[i].addr);
    return "";
}

static void host_path(HostFs *fs, const char *p, char *out, size_t n) {
    snprintf(out, n, "%s%s%s", fs->root, p[0] == '/' ? "" : "/", p);
}

static uint32_t host_result(void) {
    switch (os_file_error()) {
    case OS_ERR_NOT_FOUND: return FS_PATH_NOT_FOUND;
    case OS_ERR_EXISTS: return FS_PATH_EXISTS;
    case OS_ERR_NOT_EMPTY: return FS_NOT_EMPTY;
    default: return MAKE_RESULT(2, 4000);
    }
}

static void file(Service *s, IpcReq *req, IpcResp *resp) {
    HostFile *f = s->state;
    switch (req->cmd) {
    case 0: {  // Read(option, offset, size) -> B
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *b = out_buf(req, 0);
        if ((uint64_t)size > b->size) size = b->size;
        uint32_t got = 0;
        pread_all(f->h, G2H(b->addr), (uint32_t)size, (uint64_t)off, &got);
        OUT(int64_t, 0) = got;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // Write(option, offset, size) <- A
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *a = in_buf(req, 0);
        if (!os_file_pwrite(f->h, G2H(a->addr), (uint64_t)size, (uint64_t)off)) resp->result = host_result();
        break;
    }
    case 2: os_file_flush(f->h); break;
    case 3: if (!os_file_set_size(f->h, (uint64_t)IN(int64_t, 0))) resp->result = host_result(); break;  // SetSize
    case 4: OUT(int64_t, 0) = (int64_t)os_file_size(f->h); resp_size(resp, 8); break;  // GetSize
    default: ipc_report_unhandled(s, req);
    }
}

static void file_close(Service *s) {
    HostFile *f = s->state;
    os_file_close(f->h);
    free(f);
}

// Directory entries (0x310 bytes: name[0x301], pad, u8 type (0 dir, 1 file), pad, s64 size) from `skip` on
typedef struct { HostDir *d; uint8_t *out; int64_t max, n, k; int skip; } ListDir;
static void list_entry(const char *name, bool isdir, uint64_t size, void *arg) {
    ListDir *l = arg;
    if ((isdir && !(l->d->mode & 1)) || (!isdir && !(l->d->mode & 2))) return;
    if (l->k++ < l->skip) return;
    if (l->out && l->n < l->max) {
        uint8_t *ent = l->out + l->n * 0x310;
        memset(ent, 0, 0x310);
        strncpy((char *)ent, name, 0x300);
        ent[0x304] = isdir ? 0 : 1;
        if (!isdir) *(int64_t *)(ent + 0x308) = (int64_t)size;
        l->n++;
    }
}
static int64_t list_dir(HostDir *d, uint8_t *out, int64_t max, int skip, int64_t *total) {
    ListDir l = {d, out, max, 0, 0, skip};
    os_dir_each(d->path, list_entry, &l);
    if (total) *total = l.k;
    return l.n;
}

static void directory(Service *s, IpcReq *req, IpcResp *resp) {
    HostDir *d = s->state;
    switch (req->cmd) {
    case 0: {  // Read -> B buffer of entries
        IpcBuf *b = out_buf(req, 0);
        int64_t n = list_dir(d, G2H(b->addr), (int64_t)(b->size / 0x310), d->pos, NULL);
        d->pos += (int)n;
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // GetEntryCount
        int64_t total = 0;
        list_dir(d, NULL, 0, 0, &total);
        OUT(int64_t, 0) = total;
        resp_size(resp, 8);
        break;
    }
    }
}

static int rm_rf(const char *p, bool keep_root);
static void rm_entry(const char *name, bool isdir, uint64_t size, void *arg) {
    (void)isdir, (void)size;
    char c[1400];
    snprintf(c, sizeof c, "%s/%s", (const char *)arg, name);
    rm_rf(c, false);
}
static int rm_rf(const char *p, bool keep_root) {
    int t = os_path_type(p);
    if (!t) return -1;
    if (t == 1) return os_file_remove(p) ? 0 : -1;
    os_dir_each(p, rm_entry, (void *)p);
    return keep_root ? 0 : (os_dir_remove(p) ? 0 : -1);
}

static void filesystem(Service *s, IpcReq *req, IpcResp *resp) {
    HostFs *fs = s->state;
    char p[2048], p2[2048];
    host_path(fs, in_path(req, 0), p, sizeof p);
    switch (req->cmd) {
    case 0: {  // CreateFile(option, size)
        OsFile h = os_file_open(p, OS_OPEN_WRITE | OS_OPEN_CREATE_NEW);
        if (h == OS_FILE_NONE) { resp->result = host_result(); break; }
        os_file_set_size(h, (uint64_t)IN(int64_t, 8));
        os_file_close(h);
        break;
    }
    case 1:  // DeleteFile
        if (!os_file_remove(p)) resp->result = host_result();
        {
            static int nlog;  // (what a game deletes of its saves: the first few)
            if (nlog++ < 20) LOG("[fs] DeleteFile %s: %#x\n", p, resp->result);
        }
        break;
    case 2: if (!os_dir_make(p)) resp->result = host_result(); break;
    case 3: if (!os_dir_remove(p)) resp->result = host_result(); break;
    case 4: if (rm_rf(p, false)) resp->result = FS_PATH_NOT_FOUND; break;
    case 5: case 6:
        host_path(fs, in_path(req, 1), p2, sizeof p2);
        if (!os_path_rename(p, p2)) resp->result = host_result();
        break;
    case 7: {  // GetEntryType
        int t = os_path_type(p);
        if (!t) { resp->result = FS_PATH_NOT_FOUND; break; }
        OUT(uint32_t, 0) = t == 2 ? 0 : 1;
        resp_size(resp, 4);
        break;
    }
    case 8: {  // OpenFile(mode)
        uint32_t mode = IN(uint32_t, 0);
        OsFile h = os_file_open(p, OS_OPEN_READ | ((mode & 2) ? OS_OPEN_WRITE : 0));
        if (h == OS_FILE_NONE) {
            resp->result = host_result();
            static int nlog;  // (a save the game can't find is one it overwrites: the paths it asked for)
            if (nlog++ < 20) LOG("[fs] OpenFile %s (mode %u): %#x\n", p, mode, resp->result);
            break;
        }
        HostFile *f = calloc(1, sizeof *f);
        f->h = h;
        snprintf(f->path, sizeof f->path, "%s", p);
        Service *fsvc = service_new("IFile", file, f);
        fsvc->on_close = file_close;
        ipc_return_object(resp, fsvc);
        break;
    }
    case 9: {  // OpenDirectory(mode)
        if (os_path_type(p) != 2) { resp->result = FS_PATH_NOT_FOUND; break; }
        HostDir *hd = calloc(1, sizeof *hd);
        hd->mode = (int)IN(uint32_t, 0);
        snprintf(hd->path, sizeof hd->path, "%s", p);
        ipc_return_object(resp, service_new("IDirectory", directory, hd));
        break;
    }
    case 10: break;  // Commit
    case 11: case 12: OUT(int64_t, 0) = 0x40000000; resp_size(resp, 8); break;  // free / total space
    case 13: rm_rf(p, true); break;  // CleanDirectoryRecursively
    case 14: memset(resp->data, 0, 0x20); resp_size(resp, 0x20); break;  // GetFileTimeStampRaw
    default: ipc_report_unhandled(s, req);
    }
}

static Service *open_host_fs(const char *sub) {
    HostFs *fs = calloc(1, sizeof *fs);
    snprintf(fs->root, sizeof fs->root, "%s/%s", save_dir(), sub);
    char dir[1100];
    snprintf(dir, sizeof dir, "%s", fs->root);
    for (char *q = dir + 1; *q; q++)
        if (*q == '/') { *q = 0; os_dir_make(dir); *q = '/'; }
    os_dir_make(dir);
    LOG("[fs] mounted host directory %s\n", fs->root);
    return service_new("IFileSystem", filesystem, fs);
}

// ------------------------------------------------------------------ fsp-srv
// ISaveDataInfoReader with nothing to list: ReadSaveDataInfo (0) -> count 0. The saves a game opens are its folders
// under save/; there are no cache storages or other programs' saves to enumerate
static void save_info_reader(Service *s, IpcReq *req, IpcResp *resp) {
    if (req->cmd == 0) { OUT(int64_t, 0) = 0; resp_size(resp, 8); }
    else ipc_report_unhandled(s, req);
}

SERVICE("fsp-srv", fsp_srv) {
    (void)s;
    switch (req->cmd) {
    case 1: break;  // SetCurrentProcess
    // OpenSaveDataInfoReader / ...BySaveDataSpaceId / ...OnlyCacheStorage (totk: nn::fs::OpenCacheStorageList; a zeroed
    // answer, no object, crashed its save thread at the first read)
    case 60: case 61: case 62: ipc_return_object(resp, service_new("ISaveDataInfoReader", save_info_reader, NULL)); break;
    case 18: ipc_return_object(resp, open_host_fs("sdcard")); break;  // OpenSdCardFileSystem
    case 22: break;  // CreateSaveDataFileSystem
    case 51: case 53: {  // OpenSaveDataFileSystem / OpenReadOnlySaveDataFileSystem(space, attribute)
        // attribute.program_id of another application: its save data is not on this console (TargetNotFound, as
        // the console answers). Pikmin 4 looks for its demo's save that way (MountSaveDataReadOnly with the demo's
        // id); this game's own directory came back, so it found a demo save that wasn't there (the import prompt)
        // and its boot went another way.
        extern uint64_t g_program_id;
        uint64_t pid = IN(uint64_t, 8);
        if (pid && g_program_id && pid != g_program_id) {
            static int nlog;
            if (nlog++ < 4) LOG("[fs] save data of program %016llx: not on this console\n", (unsigned long long)pid);
            resp->result = MAKE_RESULT(2, 1002);
            break;
        }
        // SaveDataAttribute (after the u8 space id, at +8): program id +0, user id +8, static save id +0x18, type +0x20.
        // Each kind of save is its own storage: the device save (3), bcat (2), temporary (4), cache (5) - Mario Kart 8
        // Deluxe cleans its device save at boot, and with every kind in one folder (the type was read at +0x18, the
        // static id: always 0) that deleted its account save's userdata.dat - the chosen Mii, the progress, gone at
        // each start. The account save (1; 0, the system's, the same) stays save_0, where every game's save has been;
        // the others start, the first time, as a copy of save_0 - what a game kept there before is still found.
        uint8_t type = IN(uint8_t, 0x8 + 0x20);
        char sub[64];
        snprintf(sub, sizeof sub, "save_%u", type <= 1 ? 0 : type);
        if (type > 1) {
            char dir[1100], acc[1100];
            snprintf(dir, sizeof dir, "%s/%s", save_dir(), sub);
            snprintf(acc, sizeof acc, "%s/save_0", save_dir());
            if (os_path_type(dir) != 2 && os_path_type(acc) == 2) {
                extern void host_copy_tree(const char *from, const char *to);
                host_copy_tree(acc, dir);
                LOG("[fs] save type %u: a folder of its own (%s), started from save_0\n", type, dir);
            }
        }
        ipc_return_object(resp, open_host_fs(sub));
        break;
    }
    case 200: ipc_return_object(resp, open_romfs_storage()); break;  // OpenDataStorageByCurrentProcess
    case 202: {  // OpenDataStorageByDataId(u8 storage, u64 data id): a system data archive or an add-on
        uint64_t id = IN(uint64_t, 8);
        Service *st = open_sysdata_storage(id);
        if (st) {
            ipc_return_object(resp, st);
            break;
        }
        // not installed: what the console answers for content it doesn't have (ncm ContentNotFound), which nn::fs
        // turns into TargetNotFound and hands back to the caller - PathNotFound, which it doesn't expect, aborts
        LOG("[fs] OpenDataStorageByDataId %016llX: not in data/sysdata (tools/unpack/fwsysdata.py)\n",
            (unsigned long long)id);
        resp->result = MAKE_RESULT(5, 7);
        break;
    }
    case 1005: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetGlobalAccessLogMode
    case 1003: case 1004: case 1006: break;
    case 1011: memset(resp->data, 0, 0x10); resp_size(resp, 0x10); break;
    default: ipc_report_unhandled(s, req);
    }
}
