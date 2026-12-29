// A pak entry as the shader translator makes it (SPIR-V) -> the Metal one, its code as MSL that macOS compiles
// (exec.m program_library): pipeline/shaders_msl.py's translate(sdk 'source') inside the runtime, the same bytes.
#ifndef NX_NO_XLATE
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <spirv_cross/spirv_cross_c.h>

namespace {
constexpr unsigned kMaxBuf = 14, kMaxBufCompute = 31, kAlphaSlot = 15, kPad = 16;  // (shaders_msl.py MAX_BUF, MAX_BUF_COMPUTE, NX_ALPHA_SLOT, NX_FC_PAD)
struct Rec { int kind; unsigned binding, n; size_t at; };     // kind: 0 constant / storage buffer, 1 sampled, 2 texel buffer / image

uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

const char *rebind(std::vector<uint32_t> &w, const std::vector<Rec> &recs, std::map<unsigned, unsigned> &slots, bool &support, unsigned max_buf) {
    std::map<uint32_t, size_t> binding_at, sets;
    for (size_t i = 5; i < w.size();) {
        unsigned n = w[i] >> 16, op = w[i] & 0xFFFF;
        if (!n) return "bad SPIR-V";
        if (op == 71 && n >= 4) {  // (OpDecorate: Binding, DescriptorSet)
            if (w[i + 2] == 33) binding_at[w[i + 1]] = i + 3;
            else if (w[i + 2] == 34) sets[w[i + 1]] = i + 3;
        }
        i += n;
    }
    support = false;
    for (auto &[v, a] : binding_at) support |= w[a] == 0 && sets.count(v) && w[sets[v]] == 0;
    unsigned nbuf = support, ntex = 0;
    for (auto &r : recs) if (r.kind == 0) slots[r.binding] = nbuf, nbuf += r.n;
    for (auto &r : recs) if (r.kind == 1) slots[r.binding] = ntex, ntex += r.n;  // (first: their samplers share the slot)
    unsigned nsmp = ntex;
    for (auto &r : recs) if (r.kind == 2) slots[r.binding] = ntex, ntex += r.n;
    if (nbuf > max_buf) return "more buffers than the runtime leaves";
    if (nsmp > 16) return "more than Metal's 16 samplers";
    for (auto &[v, a] : binding_at) {
        bool has = sets.count(v);
        if (w[a] == 0 && has && w[sets[v]] == 0) w[a] = 0;
        else if (slots.count(w[a])) w[a] = slots[w[a]];
        else return "a binding without a record";
        if (has) w[sets[v]] = 0;
    }
    return nullptr;
}

bool replace_all(std::string &s, size_t from, const std::string &a, const std::string &b) {
    bool any = false;
    for (size_t p = from; (p = s.find(a, p)) != std::string::npos; p += b.size()) s.replace(p, a.size(), b), any = true;
    return any;
}

const char *fix_msl(std::string &s, int stage) {
    if (stage == 1) {
        const std::string a = "nx_alpha [[buffer(";
        bool any = false;
        for (size_t p = 0; (p = s.find(a, p)) != std::string::npos; any = true) {
            p += a.size();
            s.replace(p, s.find(')', p) - p, std::to_string(kAlphaSlot));
        }
        return !any && s.find("nx_alpha_block") != std::string::npos ? "the alpha test's reference is not an argument" : nullptr;
    }
    if (stage != 0) return nullptr;
    const std::string ns = "using namespace metal;\n";
    size_t at = s.find(ns);
    if (at == std::string::npos) return "MSL without \"using namespace metal;\"";
    s.insert(at + ns.size(), "\nconstant bool nx_depth_m1 [[function_constant(0)]];\nconstant bool nx_flip_y [[function_constant(1)]];\n");
    std::map<unsigned, std::string> fc;
    const std::string cb = "constant bool ", fcs = " [[function_constant(";
    for (size_t p = 0; (p = s.find(cb, p)) != std::string::npos; p += cb.size()) {
        size_t e = s.find_first_of(" ;=\n", p + cb.size());
        if (e != std::string::npos && !s.compare(e, fcs.size(), fcs))
            fc[(unsigned)atoi(s.c_str() + e + fcs.size())] = s.substr(p + cb.size(), e - p - cb.size());
    }
    const std::string pad = "float4 nx_pad";  // (each zeroed varying: an output only while its constant is on)
    for (size_t p = 0; (p = s.find(pad, p)) != std::string::npos; p += pad.size()) {
        size_t d = p + pad.size(), e = d;
        while (e < s.size() && isdigit((unsigned char)s[e])) e++;
        const std::string u = " [[user(locn";
        if (e == d || s.compare(e, u.size(), u)) continue;
        size_t close = s.find(')', e);
        auto f = fc.find(kPad + (unsigned)atoi(s.c_str() + d));
        if (close != std::string::npos && !s.compare(close, 4, ")]];") && f != fc.end())
            s.insert(close + 1, ", function_constant(" + f->second + ")");
    }
    size_t body = s.find(" vs_main(");
    if (body == std::string::npos || !replace_all(s, body, "return out;",
            "{ if (nx_flip_y) out.gl_Position.y = -out.gl_Position.y;\n"
            "if (nx_depth_m1) out.gl_Position.z = (out.gl_Position.z + out.gl_Position.w) * 0.5;\nreturn out; }"))
        return "vs_main without \"return out;\"";
    return nullptr;
}
}  // namespace

// Takes e (freed), returns the Metal entry (malloc'd) or NULL (msg: why)
extern "C" uint8_t *nx_entry_to_msl(uint8_t *e, uint32_t *size, char *msg, size_t cap) {
    uint8_t h[6];
    memcpy(h, e + 24, 6);
    // (tools/nxshader/nxshader.cpp: the stage header at 24)
    uint32_t rec_off = rd32(e + 44), code_off = rd32(e + 48), nwords = rd32(e + 52);
    int stage = h[0];
    const char *err = nullptr;
    uint8_t *out = nullptr;
    std::vector<Rec> recs;
    size_t at = rec_off;
    for (int i = 0; i < h[1]; i++, at += 4) recs.push_back({0, rd16(e + at), 1, at});
    for (int i = 0; i < h[2]; i++, at += 8) recs.push_back({0, rd16(e + at), 1, at});
    for (int i = 0; i < h[3] + h[4]; i++, at += 20) {
        unsigned n = rd16(e + at + 12);
        recs.push_back({i >= h[3] || (rd16(e + at + 2) & 0xFF) == 2 ? 2 : 1, rd16(e + at), n ? n : 1, at});
    }
    std::vector<uint32_t> w(nwords);
    memcpy(w.data(), e + code_off, nwords * 4ull);
    std::map<unsigned, unsigned> slots;
    bool support = false;
    spvc_context ctx = nullptr;
    if (stage != 0 && stage != 1 && stage != 5) err = "a stage Metal has not";
    else err = rebind(w, recs, slots, support, stage == 5 ? kMaxBufCompute : kMaxBuf);
    if (!err && spvc_context_create(&ctx) == SPVC_SUCCESS) {
        spvc_parsed_ir ir;
        spvc_compiler c;
        spvc_compiler_options o;
        const char *text = nullptr;
        const char *entry = stage == 0 ? "vs_main" : stage == 1 ? "fs_main" : "cs_main";
        SpvExecutionModel model = stage == 0 ? SpvExecutionModelVertex : stage == 1 ? SpvExecutionModelFragment : SpvExecutionModelGLCompute;
        if (spvc_context_parse_spirv(ctx, w.data(), w.size(), &ir) || spvc_context_create_compiler(ctx, SPVC_BACKEND_MSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &c) ||
            spvc_compiler_rename_entry_point(c, "main", entry, model) || spvc_compiler_create_compiler_options(c, &o) ||
            spvc_compiler_options_set_uint(o, SPVC_COMPILER_OPTION_MSL_VERSION, SPVC_MAKE_MSL_VERSION(3, 1, 0)) ||
            spvc_compiler_options_set_bool(o, SPVC_COMPILER_OPTION_MSL_ENABLE_DECORATION_BINDING, SPVC_TRUE) ||
            spvc_compiler_options_set_bool(o, SPVC_COMPILER_OPTION_MSL_TEXTURE_BUFFER_NATIVE, SPVC_TRUE) ||
            spvc_compiler_options_set_bool(o, SPVC_COMPILER_OPTION_MSL_PAD_FRAGMENT_OUTPUT_COMPONENTS, SPVC_TRUE) ||
            spvc_compiler_install_compiler_options(c, o) || spvc_compiler_compile(c, &text)) {
            snprintf(msg, cap, "spirv-cross: %s", spvc_context_get_last_error_string(ctx));
        } else {
            std::string s = text;
            if (s.empty() || s.back() != '\n') s += '\n';
            err = fix_msl(s, stage);
            if (!err) {
                s.resize((s.size() + 3) & ~(size_t)3);
                for (auto &r : recs) { uint16_t v = (uint16_t)slots[r.binding]; memcpy(e + r.at, &v, 2); }
                if (support) e[24 + 5] |= 16;
                uint32_t n = (uint32_t)(s.size() / 4);
                memcpy(e + 52, &n, 4);
                *size = code_off + (uint32_t)s.size();
                out = (uint8_t *)malloc(*size);
                memcpy(out, e, code_off);
                memcpy(out + code_off, s.data(), s.size());
            }
        }
        spvc_context_destroy(ctx);
    }
    if (err) snprintf(msg, cap, "%s", err);
    free(e);
    return out;
}
#endif
