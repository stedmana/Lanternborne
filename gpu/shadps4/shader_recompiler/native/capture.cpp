// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S2-F14, first part): shader state files (capture.h).
#include "shader_recompiler/native/capture.h"

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/frontend/opcodes.h"
#include "shader_recompiler/frontend/tessellation.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/cache_storage.h"

namespace Shader::Native {
namespace {

static_assert(std::is_trivially_copyable_v<RuntimeInfo>);

/// The fetch shader's dwords, up to and including its s_setpc_b64 (at most 1024 dwords). Android:
/// tryDecodeInstruction, so words that are not a program end the search instead of asserting.
std::span<const u32> FetchCode(const Info& info) {
    if (!info.has_fetch_shader) {
        return {};
    }
    const auto ud = info.UserData();
    if (info.fetch_shader_sgpr_base + 1 >= ud.size()) {
        return {};
    }
    const u32* code;
    std::memcpy(&code, &ud[info.fetch_shader_sgpr_base], sizeof(code));
    if (!code) {
        return {};
    }
    Gcn::GcnCodeSlice slice(code, code + 1024);
    Gcn::GcnDecodeContext decoder;
    Gcn::GcnInst inst;
    while (!slice.atEnd()) {
        if (!decoder.tryDecodeInstruction(slice, inst)) {
            return {};
        }
        if (inst.opcode == Gcn::Opcode::S_SETPC_B64) {
            return {code, static_cast<size_t>(slice.position() - code)};
        }
    }
    return {};
}

/// What a compile reads besides the RuntimeInfo, copied out of guest memory at once (the file may
/// be written after the compile is gone).
struct Collected {
    std::vector<u32> ud, words, fetch, flat;
    std::vector<CaptureSharp> sharps;
    CaptureTess tess{};
    std::vector<u8> tess_bytes;
    u32 hw_stage = 0, sw_stage = 0, fetch_sgpr = ~0u;
    u64 hash = 0;
    std::vector<u32> vs_copy;
};

Collected Collect(const Info& info, const RuntimeInfo& runtime_info, std::span<const u32> code) {
    Collected c;
    c.hw_stage = u32(info.hw_stage);
    c.sw_stage = u32(info.sw_stage);
    c.hash = info.pgm_hash;
    c.fetch_sgpr = info.has_fetch_shader ? info.fetch_shader_sgpr_base : ~0u;
    if (info.hw_stage == HwStage::Geometry) {
        const auto& copy = runtime_info.hw.gs.vs_copy;
        c.vs_copy.assign(copy.begin(), copy.end());
    }
    const auto ud = info.UserData();
    c.ud.assign(ud.begin(), ud.end());
    c.words.assign(code.begin(), code.end());
    const auto fetch = FetchCode(info);
    c.fetch.assign(fetch.begin(), fetch.end());
    const auto flat = info.FlatUserData();
    c.flat.assign(flat.begin(), flat.end());
    // The vertex attributes' V#s: the compile reads each one's format and swizzle through a table
    // pointer in the user data (Gcn::VertexAttribute::GetSharp).
    if (!c.fetch.empty()) {
        if (const auto data = Gcn::ParseFetchShader(info)) {
            for (const auto& attrib : data->attributes) {
                if (attrib.sgpr_base == IR::NumScalarRegs) {
                    continue; // in the user data itself
                }
                const auto buffer =
                    info.ReadUdReg<AmdGpu::Buffer>(attrib.sgpr_base, attrib.dword_offset);
                CaptureSharp sharp{attrib.sgpr_base, attrib.dword_offset, {}};
                static_assert(sizeof(buffer) == sizeof(sharp.words));
                std::memcpy(sharp.words, &buffer, sizeof(sharp.words));
                c.sharps.push_back(sharp);
            }
        }
    }
    // Hull and domain shaders read the tessellation constants while they compile
    // (Info::ReadTessConstantBuffer).
    if (info.tess_consts_dword_offset >= 0) {
        const auto sgpr = static_cast<u32>(info.tess_consts_ptr_base);
        const auto offset = static_cast<u32>(info.tess_consts_dword_offset);
        const auto buffer = info.ReadUdReg<AmdGpu::Buffer>(sgpr, offset);
        if (buffer.base_address) {
            c.tess.size = sizeof(TessellationDataConstantBuffer);
            c.tess.sgpr_base = sgpr;
            c.tess.dword_offset = offset;
            std::memcpy(c.tess.words, &buffer, sizeof(c.tess.words));
            const auto* bytes = reinterpret_cast<const u8*>(VAddr(buffer.base_address));
            c.tess_bytes.assign(bytes, bytes + c.tess.size);
        }
    }
    return c;
}

/// Written under a temporary name and renamed into place: a crash leaves no cut-short file.
bool WriteFile(const std::filesystem::path& path, const RuntimeInfo& runtime_info,
               const Collected& c) {
    auto temporary = path;
    temporary += ".tmp";
    FILE* f = std::fopen(temporary.string().c_str(), "wb");
    if (!f) {
        return false;
    }
    CaptureHeader header{};
    std::memcpy(header.magic, CaptureMagic, sizeof(header.magic));
    header.version = CaptureVersion;
    header.hw_stage = c.hw_stage;
    header.sw_stage = c.sw_stage;
    header.hash = c.hash;
    header.runtime_info_size = sizeof(RuntimeInfo);
    header.user_data_count = u32(c.ud.size());
    header.code_dwords = u32(c.words.size());
    header.fetch_dwords = u32(c.fetch.size());
    header.fetch_sgpr = c.fetch_sgpr;
    header.flat_dwords = u32(c.flat.size());
    bool ok = std::fwrite(&header, sizeof(header), 1, f) == 1 &&
              std::fwrite(&runtime_info, sizeof(RuntimeInfo), 1, f) == 1;
    const auto put = [&](const auto& v) {
        if (!v.empty()) {
            ok = ok && std::fwrite(v.data(), sizeof(v[0]), v.size(), f) == v.size();
        }
    };
    put(c.ud);
    put(c.words);
    put(c.fetch);
    put(c.flat);
    const u32 sharp_count = u32(c.sharps.size());
    ok = ok && std::fwrite(&sharp_count, sizeof(sharp_count), 1, f) == 1;
    put(c.sharps);
    ok = ok && std::fwrite(&c.tess, sizeof(c.tess), 1, f) == 1;
    put(c.tess_bytes);
    if (HwStage(c.hw_stage) == HwStage::Geometry && !c.vs_copy.empty()) {
        const auto& copy = c.vs_copy;
        const u32 trailer[2] = {u32(copy.size()), CopyTrailerMagic};
        ok = ok && std::fwrite(copy.data(), 4, copy.size(), f) == copy.size() &&
             std::fwrite(trailer, sizeof(trailer), 1, f) == 1;
    }
    ok = std::fclose(f) == 0 && ok;
    std::error_code error;
    if (ok) {
        std::filesystem::rename(temporary, path, error);
    }
    if (!ok || error) {
        std::filesystem::remove(temporary, error);
        return false;
    }
    return true;
}

/// The files are written on a thread of their own, not inside the compile time a new shader costs
/// the frame. What a file holds is collected at once; only the writing waits.
class FileWriter {
public:
    static void Run(std::function<void()> job) {
        static FileWriter* writer = new FileWriter(); // never stopped: pending files at exit are lost
        {
            std::scoped_lock lk{writer->lock};
            writer->jobs.push_back(std::move(job));
        }
        writer->ready.notify_one();
    }

private:
    FileWriter() {
        std::thread([this] {
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock lk{lock};
                    ready.wait(lk, [this] { return !jobs.empty(); });
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
                job();
            }
        }).detach();
    }
    std::mutex lock;
    std::condition_variable ready;
    std::deque<std::function<void()>> jobs;
};

std::mutex state_mutex;
std::unordered_set<u64> states_seen;
bool states_failed = false;
u32 states_written = 0;

} // namespace

bool StatesEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SHADER_STATES");
        return env && env[0] == '1';
    }();
    return enabled;
}

void StoreState(const Info& info, const RuntimeInfo& runtime_info, std::span<const u32> code,
                size_t perm_idx) {
    if (!StatesEnabled() || code.empty() || perm_idx >= 4096) {
        return;
    }
    {
        std::scoped_lock lk{state_mutex};
        if (states_failed || !states_seen.insert(info.pgm_hash * 4096 + perm_idx).second) {
            return;
        }
    }
    const auto dir = Storage::DataBase::Instance().FolderPath();
    if (dir.empty()) {
        return; // no cache, or the archive form of it
    }
    char name[64];
    std::snprintf(name, sizeof(name), "0x%016llx_%zu%s", (unsigned long long)info.pgm_hash,
                  perm_idx, StateExtension);
    const auto path = dir / name;
    auto c = std::make_shared<const Collected>(Collect(info, runtime_info, code));
    FileWriter::Run([path, dir, runtime_info, c] {
        std::error_code error;
        if (std::filesystem::exists(path, error)) {
            return;
        }
        std::scoped_lock lk{state_mutex};
        if (states_failed) {
            return;
        }
        if (!WriteFile(path, runtime_info, *c)) {
            states_failed = true;
            std::printf("Shader states: cannot write in %s; off for this session\n",
                        dir.string().c_str());
            return;
        }
        if (++states_written == 1) {
            std::printf("Shader states: new shaders' compile inputs kept beside the cache "
                        "(BB_SHADER_STATES=1)\n");
        }
    });
}

} // namespace Shader::Native
