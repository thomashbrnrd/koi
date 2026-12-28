// nxxlate: pipeline/shaders.py's offline translator - nxs_translate (nxshader.cpp, the runtime's fallback calls the
// same function) over a batch of stage jobs, on every core.
//
//   nxxlate <batch.tsv> <output dir> <base dir> [-j threads] [--spv]
//
// A batch line (pipeline/shaders.py write_batch), tab-separated:
//   key  stage (vs | fs | gs | cs; vs2 / fs2 / cs2: Switch 2 SM86 code, xlate.h NxsJob.native)  code file  c1 file (- none)  kinds (32 digits 0 float 1 sint 2 uint; gs: the
//   input topology first)
//   work group x,y,z  shared memory bytes  textures (cbuf:offset:type:kind,... - none; xlate.h NxsTex)
// Files are relative to the base dir. Output per job: <key>.entry (the pak entry), <key>.notes (the translator's
// warnings, if any), or <key>.fail (why it can't be translated; also "FAIL <key>: ..." on stderr). --spv: the stage's
// SPIR-V as <key>.<stage>.spv too (debugging: spirv-val, spirv-dis).
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "xlate.h"

namespace {

std::vector<uint8_t> ReadFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        return {};
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool WriteFile(const std::string& path, const void* data, size_t size) {
    const std::string tmp{path + ".tmp"};
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            return false;
        }
        f.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        if (!f) {
            return false;
        }
    }
    std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

std::vector<std::string> Split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    std::istringstream in(s);
    while (std::getline(in, cur, sep)) {
        out.push_back(cur);
    }
    return out;
}

struct Job {
    std::string key, stage, code, c1, kinds, local, shared, tex;
};

std::mutex out_lock;

bool Run(const Job& j, const std::string& out_dir, const std::string& base, bool spv) {
    NxsJob job{};
    const std::string st{j.stage.substr(0, 2)};
    job.stage = st == "vs" ? 0 : st == "fs" ? 1 : st == "gs" ? 2 : st == "ts" ? 3 : st == "ms" ? 4 : 5;
    job.native = j.stage.size() == 3 && j.stage[2] == '2';  // (vs2 / fs2 / cs2: Switch 2 code)
    const std::vector<uint8_t> code{ReadFile(base + "/" + j.code)};
    const std::vector<uint8_t> c1{j.c1 == "-" ? std::vector<uint8_t>{} : ReadFile(base + "/" + j.c1)};
    std::string why;
    if (code.empty()) {
        why = "no code file " + j.code;
    }
    job.code = code.data();
    job.code_size = static_cast<uint32_t>(code.size());
    job.c1 = c1.empty() ? nullptr : c1.data();
    job.c1_size = static_cast<uint32_t>(c1.size());
    for (size_t i = 0; i < 32 && i < j.kinds.size(); ++i) {
        job.kinds[i] = static_cast<uint8_t>(j.kinds[i] - '0');
    }
    const auto local{Split(j.local, ',')};
    for (size_t i = 0; i < 3; ++i) {
        job.local[i] = i < local.size() ? static_cast<uint32_t>(std::strtoul(local[i].c_str(), nullptr, 10)) : 1;
    }
    job.shared = static_cast<uint32_t>(std::strtoul(j.shared.c_str(), nullptr, 10));
    std::vector<NxsTex> tex;
    if (j.tex != "-") {
        for (const std::string& t : Split(j.tex, ',')) {
            const auto f{Split(t, ':')};
            if (f.size() != 4) {
                continue;
            }
            NxsTex x{};
            x.cbuf = static_cast<uint8_t>(std::atoi(f[0].c_str()));
            x.offset = static_cast<uint16_t>(std::atoi(f[1].c_str()));
            x.type = static_cast<uint8_t>(std::atoi(f[2].c_str()));
            x.kind = static_cast<uint8_t>(std::atoi(f[3].c_str()));
            tex.push_back(x);
        }
    }
    job.ntex = static_cast<int>(tex.size());
    job.tex = tex.data();

    const std::string stem{out_dir + "/" + j.key};
    uint8_t* entry{};
    uint32_t size{};
    char msg[512] = {}, notes[4096] = {};
    if (why.empty()) {
        entry = nxs_translate(&job, &size, msg, sizeof msg, notes, sizeof notes);
        if (!entry) {
            why = msg;
        }
    }
    if (notes[0]) {
        WriteFile(stem + ".notes", notes, std::strlen(notes));
    }
    if (!entry) {
        WriteFile(stem + ".fail", why.data(), why.size());
        std::lock_guard lk{out_lock};
        std::fprintf(stderr, "FAIL %s: %s\n", j.key.c_str(), why.c_str());
        return false;
    }
    bool ok{true};
    if (spv) {  // (the SPIR-V: its offset at the stage header's +24, its words at +28)
        uint32_t off{}, words{};
        std::memcpy(&off, entry + 24 + 24, 4);
        std::memcpy(&words, entry + 24 + 28, 4);
        ok &= WriteFile(stem + "." + j.stage + ".spv", entry + off, size_t{words} * 4);
    }
    ok &= WriteFile(stem + ".entry", entry, size);
    std::free(entry);
    if (!ok) {
        std::lock_guard lk{out_lock};
        std::fprintf(stderr, "FAIL %s: can't write %s\n", j.key.c_str(), stem.c_str());
    }
    return ok;
}

} // Anonymous namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: nxxlate <batch.tsv> <output dir> <base dir> [-j threads] [--spv]\n");
        return 2;
    }
    const std::string batch{argv[1]}, out_dir{argv[2]}, base{argv[3]};
    unsigned threads{std::max(1u, std::thread::hardware_concurrency())};
    bool spv{false};
    for (int i = 4; i < argc; ++i) {
        if (!std::strcmp(argv[i], "-j") && i + 1 < argc) {
            threads = std::max(1, std::atoi(argv[++i]));
        } else if (!std::strcmp(argv[i], "--spv")) {
            spv = true;
        }
    }
    std::vector<Job> jobs;
    std::ifstream in(batch);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto f{Split(line, '\t')};
        if (f.size() < 8) {
            continue;
        }
        jobs.push_back({f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]});
    }
    std::atomic<size_t> next{0}, ok{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < std::min<size_t>(threads, std::max<size_t>(jobs.size(), 1)); ++t) {
        pool.emplace_back([&] {
            for (size_t i; (i = next++) < jobs.size();) {
                ok += Run(jobs[i], out_dir, base, spv) ? 1 : 0;
            }
        });
    }
    for (auto& t : pool) {
        t.join();
    }
    std::printf("translated %zu ok, %zu failed\n", ok.load(), jobs.size() - ok.load());
    return ok == jobs.size() ? 0 : 1;
}
