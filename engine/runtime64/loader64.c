// NSO loading, relocation and symbol resolution for 64-bit modules (LAS's runtime/loader.c: Elf64 RELA).
// main's imports from sdk bind to host functions where one is registered by name (HLE_FUNC).
#include "rt64.h"
#ifdef NX_CPU_NCE
#include "cpu_nce/nce.h"
#endif

Module g_modules[256];
int g_nmodules;

enum { DT_NULL = 0, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8,
       DT_JMPREL = 23, DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26, DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28,
       DT_RELRSZ = 35, DT_RELR = 36, DT_GNU_HASH = 0x6ffffef5 };
enum { R_ABS64 = 257, R_GLOB_DAT = 1025, R_JUMP_SLOT = 1026, R_RELATIVE = 1027 };

typedef struct { uint32_t name; uint8_t info, other; uint16_t shndx; uint64_t value, size; } Elf64Sym;
typedef struct { uint64_t off, info; int64_t addend; } Elf64Rela;
typedef struct { uint32_t name, value, size; uint8_t info, other; uint16_t shndx; } Elf32Sym;

static size_t lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) {
    const uint8_t *s = src, *se = src + srclen;
    uint8_t *d = dst, *de = dst + dstlen;
    while (s < se) {
        uint8_t tok = *s++;
        size_t lit = tok >> 4;
        if (lit == 15) { uint8_t b; do { b = *s++; lit += b; } while (b == 255); }
        if (d + lit > de || s + lit > se) break;
        memcpy(d, s, lit);
        d += lit; s += lit;
        if (s >= se) break;
        size_t off = s[0] | (s[1] << 8);
        s += 2;
        size_t ml = tok & 15;
        if (ml == 15) { uint8_t b; do { b = *s++; ml += b; } while (b == 255); }
        ml += 4;
        uint8_t *m = d - off;
        if (m < dst || d + ml > de) break;
        if (off >= 8 && d + ml + 8 <= de) {  // (8 bytes at a time: the bytes read are never ones this copy writes)
            uint8_t *e = d + ml;
            do { memcpy(d, m, 8); d += 8; m += 8; } while (d < e);
            d = e;
        } else {
            while (ml--) *d++ = *m++;
        }
    }
    return d - dst;
}

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len);
    if (fread(p, 1, *len, f) != *len) { free(p); p = NULL; }
    fclose(f);
    return p;
}

static void parse_dynamic(Module *m);

static void load_nso(Module *m, const char *path, uint64_t base) {
#ifdef NX_CPU_NCE
    (void)path;  // (NCE: the rewritten image embedded in this executable - cpu_nce/nce.c - not the NSO file)
    nce_map_module(m, base);
    parse_dynamic(m);
    LOG("mapped %-7s at %llx size %llx syms %llu (NCE)\n", m->name, (unsigned long long)base,
        (unsigned long long)m->size, (unsigned long long)m->nsyms);
    return;
#endif
    size_t len;
    uint8_t *raw = read_file(path, &len);
    if (!raw || memcmp(raw, "NSO0", 4)) FATAL("cannot load %s\n", path);
    uint32_t flags = *(uint32_t *)(raw + 0xC);
    uint32_t seg[3][3];  // file_off, mem_off, size
    for (int i = 0; i < 3; i++) memcpy(seg[i], raw + 0x10 + i * 0x10, 12);
    uint32_t bss = *(uint32_t *)(raw + 0x3C);
    uint64_t size = (seg[2][1] + seg[2][2] + bss + 0x3FFF) & ~0x3FFFull;
    kernel_commit(base, size);
    for (int i = 0; i < 3; i++) {
        uint32_t csize = *(uint32_t *)(raw + 0x60 + i * 4);
        uint8_t *dst = (uint8_t *)G2H(base) + seg[i][1];
        if (flags & (1 << i)) {
            size_t got = lz4_decompress(raw + seg[i][0], csize, dst, seg[i][2]);
            if (got != seg[i][2]) FATAL("lz4 %s seg %d: %zu != %u\n", path, i, got, seg[i][2]);
        } else {
            memcpy(dst, raw + seg[i][0], seg[i][2]);
        }
    }
    free(raw);
    m->base = base;
    m->size = size;
    m->text_off = seg[0][1]; m->text_size = seg[0][2];
    m->ro_off = seg[1][1];   m->ro_size = seg[1][2];
    m->data_off = seg[2][1]; m->data_size = seg[2][2] + bss;

    parse_dynamic(m);
    LOG("loaded %-7s at %llx size %llx syms %llu\n", m->name, (unsigned long long)base, (unsigned long long)size,
        (unsigned long long)m->nsyms);
}

static bool read_dyn(uint64_t at, uint64_t d[2]) {
    d[0] = LDPTR(at, 0);
    d[1] = LDPTR(at, 1);
    return d[0] != DT_NULL;
}

// MOD0 -> the dynamic section's symbol table, init / fini (the same in NSOs and NROs)
static void parse_dynamic(Module *m) {
    bool a32 = arm32_module(m);
    uint64_t base = m->base;
    uint32_t mod0 = LD32(base + 4);
    uint64_t mod = base + mod0;
    m->dynamic = mod + (int32_t)LD32(mod + 4);
    for (uint64_t at = m->dynamic, d[2]; read_dyn(at, d); at += a32 ? 8 : 16) {
        switch (d[0]) {
        case DT_SYMTAB: m->symtab = base + d[1]; break;
        case DT_STRTAB: m->strtab = base + d[1]; break;
        case DT_HASH: m->hash = base + d[1]; m->nsyms = LD32(base + d[1] + 4); break;
        case DT_GNU_HASH: m->gnu_hash = base + d[1]; break;
        case 12: m->init = base + d[1]; break;  // DT_INIT
        case 13: m->fini = base + d[1]; break;  // DT_FINI
        case DT_INIT_ARRAY: m->init_array = base + d[1]; break;
        case DT_INIT_ARRAYSZ: m->init_array_sz = d[1]; break;
        case DT_FINI_ARRAY: m->fini_array = base + d[1]; break;
        case DT_FINI_ARRAYSZ: m->fini_array_sz = d[1]; break;
        }
    }
    if (!m->hash && m->gnu_hash) {
        // DT_GNU_HASH (nbucket, symoffset, bloom size, bloom shift, bloom[], bucket[], chain[]) has no symbol count:
        // the last chain from the highest bucket ends (bit 0 set) at the last symbol
        const uint32_t *gh = G2H(m->gnu_hash);
        uint32_t nb = gh[0], symoff = gh[1];
        const uint32_t *bucket = gh + 4 + gh[2] * 2, *chain = bucket + nb;
        uint32_t last = 0;
        for (uint32_t i = 0; i < nb; i++) if (bucket[i] > last) last = bucket[i];
        if (last < symoff) m->nsyms = symoff;
        else {
            while (!(chain[last - symoff] & 1)) last++;
            m->nsyms = last + 1;
        }
    }
}

Module *loader_add_nro(const char *name, uint64_t base, uint64_t size) {
    if (g_nmodules == 256) FATAL("too many modules\n");
    Module *m = &g_modules[g_nmodules];
    memset(m, 0, sizeof *m);
    m->name = strdup(name);
    m->base = base;
    m->size = size;
    m->text_off = LD32(base + 0x20); m->text_size = LD32(base + 0x24);
    m->ro_off = LD32(base + 0x28);   m->ro_size = LD32(base + 0x2c);
    m->data_off = LD32(base + 0x30); m->data_size = LD32(base + 0x34) + LD32(base + 0x38);
    parse_dynamic(m);
    __atomic_store_n(&g_nmodules, g_nmodules + 1, __ATOMIC_RELEASE);  // (lookups on other threads see it complete)
    return m;
}

void loader_remove_nro(uint64_t base) {  // (slot kept, emptied: lookups skip it)
    for (int i = 0; i < g_nmodules; i++)
        if (g_modules[i].base == base) { g_modules[i].nsyms = 0; g_modules[i].size = 0; }
}

static Elf64Sym *sym_read(Module *m, uint64_t i, Elf64Sym *to) {
    if (!g_arm32) return (Elf64Sym *)G2H(m->symtab) + i;
    const Elf32Sym *s = (const Elf32Sym *)G2H(m->symtab) + i;
    *to = (Elf64Sym){s->name, s->info, s->other, s->shndx, s->value, s->size};
    return to;
}
#define sym(m, i) sym_read(m, i, &(Elf64Sym){0})
static const char *symname(Module *m, Elf64Sym *s) { return (const char *)G2H(m->strtab + s->name); }

static uint32_t elf_hash(const char *name) {
    uint32_t h = 0;
    for (const uint8_t *p = (const uint8_t *)name; *p; p++) {
        h = (h << 4) + *p;
        uint32_t g = h & 0xF0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

// Through each module's DT_HASH (nbucket, nchain, bucket[nbucket], chain[nchain]) rather than a scan of every
// symbol: a scan per import took ~4 ms against toad's 75k symbols, 13 s for main's 3000 imports.
uint64_t loader_find_symbol(const char *name) {
    uint32_t h = elf_hash(name), gh = 5381;
    for (const uint8_t *p = (const uint8_t *)name; *p; p++) gh = gh * 33 + *p;
    for (int mi = 0; mi < g_nmodules; mi++) {
        Module *m = &g_modules[mi];
        if (!m->nsyms) continue;  // (also NROs unmapped by loader_remove_nro)
        if (!m->hash) {  // DT_GNU_HASH: a chain is the run of symbols from bucket[gh % nbucket], bit 0 set on its last
            const uint32_t *t = G2H(m->gnu_hash);
            uint32_t nb = t[0], symoff = t[1];
            const uint32_t *bucket = t + 4 + t[2] * 2, *chain = bucket + nb;
            for (uint32_t i = bucket[gh % nb]; i >= symoff && i < m->nsyms; i++) {
                uint32_t ch = chain[i - symoff];
                Elf64Sym *s = sym(m, i);
                if ((ch | 1) == (gh | 1) && s->shndx && !strcmp(symname(m, s), name)) return m->base + s->value;
                if (ch & 1) break;
            }
            continue;
        }
        const uint32_t *ht = G2H(m->hash);
        uint32_t nbucket = ht[0];
        const uint32_t *chain = ht + 2 + nbucket;
        for (uint32_t i = ht[2 + h % nbucket]; i && i < m->nsyms; i = chain[i]) {
            Elf64Sym *s = sym(m, i);
            if (s->shndx && !strcmp(symname(m, s), name)) return m->base + s->value;
        }
    }
    return 0;
}

const char *loader_symbol_at(uint64_t addr, uint64_t *offset) {
    const char *best = NULL;
    uint64_t best_addr = 0;
    for (int mi = 0; mi < g_nmodules; mi++) {
        Module *m = &g_modules[mi];
        if (addr < m->base || addr >= m->base + m->size) continue;
        for (uint64_t i = 1; i < m->nsyms; i++) {
            Elf64Sym *s = sym(m, i);
            uint64_t a = m->base + s->value;
            if (s->shndx && (s->info & 0xF) == 2 && a <= addr && a > best_addr) {
                best = symname(m, s);
                best_addr = a;
            }
        }
    }
    if (offset) *offset = addr - best_addr;
    return best;
}

static uint64_t resolve(Module *m, uint32_t symidx) {
    Elf64Sym *s = sym(m, symidx);
    const char *name = symname(m, s);
    if (*name) {  // (HLE_FORCE: "!" + name)
        char forced[512];
        snprintf(forced, sizeof forced, "!%s", name);
        HostFn f = hle_lookup_impl(forced);
        if (f) return hle_register(forced, f);
    }
    if (s->shndx) {
        // rtld: a default-visibility symbol resolves globally, in load order (main first), even where this module defines
        // it; hidden/protected ones stay in the module. Games override operator new/delete in main for the SDK too, and
        // lm3 loads two SDKs (subsdk0 nnSdkEn, sdk nnSdk): the second's _init runs on the first's initialized state.
        uint64_t a = (s->other & 3) ? 0 : loader_find_symbol(name);
        return a ? a : m->base + s->value;
    }
    HostFn impl = hle_lookup_impl(name);
    if (impl) return hle_register(name, impl);  // host implementation wins over the guest SDK's
    uint64_t a = loader_find_symbol(name);
    if (a) return a;
    if ((s->info >> 4) == 2) return 0;  // weak undefined
    return hle_register(name, NULL);
}

// 32-bit modules: Elf32_Rel, the addend in place
static void relocate32(Module *m) {
    uint64_t rel = 0, relsz = 0, jmprel = 0, pltsz = 0;
    int stubs = 0, count = 0;
    for (uint64_t at = m->dynamic, d[2]; read_dyn(at, d); at += 8) {
        if (d[0] == 17) rel = m->base + d[1];  // DT_REL
        if (d[0] == 18) relsz = d[1];          // DT_RELSZ
        if (d[0] == DT_JMPREL) jmprel = m->base + d[1];
        if (d[0] == DT_PLTRELSZ) pltsz = d[1];
    }
    for (int pass = 0; pass < 2; pass++)
        for (uint64_t at = pass ? jmprel : rel, end = at + (pass ? pltsz : relsz); at < end; at += 8, count++) {
            uint32_t *where = G2H(m->base + LD32(at)), info = LD32(at + 4), type = info & 0xFF;
            if (type == 23) { *where += (uint32_t)m->base; continue; }  // R_ARM_RELATIVE
            if (type != 2 && type != 21 && type != 22) FATAL("%s: reloc type %u\n", m->name, type);  // ABS32, GLOB_DAT, JUMP_SLOT
            uint64_t s = resolve(m, info >> 8);
            *where = s ? (uint32_t)s + (type == 2 ? *where : 0) : 0;
            stubs += hle_is_host_addr(s);
        }
    LOG("relocated %-7s (%d relocations, %d imports bound to host functions)\n", m->name, count, stubs);
}

static void relocate(Module *m) {
    if (g_arm32) { relocate32(m); return; }
    uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0, relr = 0, relrsz = 0;
    for (uint64_t *d = G2H(m->dynamic); d[0] != DT_NULL; d += 2) {
        if (d[0] == DT_RELA) rela = m->base + d[1];
        if (d[0] == DT_RELASZ) relasz = d[1];
        if (d[0] == DT_JMPREL) jmprel = m->base + d[1];
        if (d[0] == DT_PLTRELSZ) pltsz = d[1];
        if (d[0] == DT_RELR) relr = m->base + d[1];
        if (d[0] == DT_RELRSZ) relrsz = d[1];
    }
    int stubs = 0, count = 0;
    // DT_RELR (packed R_RELATIVE, the addend in place): an even entry is an address, an odd one a bitmap of the 63
    // words after the last address (bit n: word n-1), each bitmap moving on by 63 words
    const uint64_t *rr = relr ? G2H(relr) : NULL;
    uint64_t *next = NULL;
    for (uint64_t i = 0; i < relrsz / 8; i++) {
        uint64_t e = rr[i];
        if (!(e & 1)) {
            next = G2H(m->base + e);
            *next++ += m->base;
            count++;
        } else {
            for (int b = 1; b < 64; b++)
                if (e >> b & 1) next[b - 1] += m->base, count++;
            next += 63;
        }
    }
    // (each symbol resolved once: most are named by many relocations - main's GOT and PLT entries, its vtables)
    uint64_t *memo = calloc(m->nsyms ? m->nsyms : 1, sizeof *memo);
    uint8_t *known = calloc(m->nsyms ? m->nsyms : 1, 1);
    for (int pass = 0; pass < 2; pass++) {
        Elf64Rela *r = G2H(pass ? jmprel : rela);
        uint64_t n = (pass ? pltsz : relasz) / sizeof(Elf64Rela);
        for (uint64_t i = 0; i < n; i++, count++) {
            uint64_t *where = G2H(m->base + r[i].off);
            uint32_t type = (uint32_t)r[i].info, si = (uint32_t)(r[i].info >> 32);
            switch (type) {
            case R_RELATIVE: *where = m->base + r[i].addend; break;
            case R_ABS64:
            case R_GLOB_DAT:
            case R_JUMP_SLOT: {
                uint64_t s;
                if (si < m->nsyms && known[si]) s = memo[si];
                else {
                    s = resolve(m, si);
                    if (si < m->nsyms) memo[si] = s, known[si] = 1;
                }
                *where = s ? s + r[i].addend : 0;
                if (hle_is_host_addr(s)) stubs++;
                break;
            }
            // TLS_DTPMOD64 / DTPREL64 / TPREL64 / TLSDESC: the SDK's own __nnmusl_init_dso does them when the
            // module's init registers its TLS (Switch 2 Fire Emblem's subsdk0, DLSS); rtld leaves them too
            case 1028: case 1029: case 1030: case 1031: break;
            default: FATAL("%s: reloc type %u\n", m->name, type);
            }
        }
    }
    free(memo);
    free(known);
    LOG("relocated %-7s (%d relocations, %d imports bound to host functions)\n", m->name, count, stubs);
}

typedef struct { Module *m; uint64_t base; char path[1024]; } LoadJob;
static void load_job(void *arg) {
    LoadJob *j = arg;
    load_nso(j->m, j->path, j->base);
}

void loader_load(const char *exefs) {
    // (each module read and decompressed on a thread of its own: Smash's main is 86 MB of LZ4 next to its two SDKs)
    static LoadJob jobs[64];
    OsThread th[64];
    int nj = 0;
    uint64_t t0 = os_now_ns();
    for (int i = 0; i < g_game_nmodules && nj < 64; i++) {
        if (g_game_modules[i].nro_build_id) continue;  // (NROs: mapped later, through ldr:ro)
        Module *m = &g_modules[g_nmodules++];
        m->name = g_game_modules[i].name;
        jobs[nj] = (LoadJob){m, g_game_modules[i].base};
        snprintf(jobs[nj].path, sizeof jobs[nj].path, "%s/%s", exefs, m->name);
        th[nj] = os_thread_create(load_job, &jobs[nj], 1 << 20);
        nj++;
    }
    for (int j = 0; j < nj; j++) os_thread_join(th[j]);
    uint64_t t1 = os_now_ns();
    for (int i = 0; i < g_nmodules; i++) relocate(&g_modules[i]);
    LOG("[boot] modules read and decompressed %.0f ms, relocated %.0f ms\n", (t1 - t0) / 1e6, (os_now_ns() - t1) / 1e6);
#ifdef NX_CPU_NCE
    nce_modules_ready();
#endif
}
