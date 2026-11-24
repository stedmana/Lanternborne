// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of the GCN to SPIR-V lifter (gpu/shim/lifter) as built for Android: lifts every
// program streamed on stdin (stream_programs.py, from the game's shader bundles) in the lifter's
// discover mode, with an Adreno/Turnip-like option set, and writes the lifted modules for
// spirv-val. Discover mode assigns its own resource slots, so this proves coverage and valid
// SPIR-V, not equal behaviour with the recompiler (that needs captured runtime states).
//
//   lifter_lab <out dir> [--profile turnip|turnip-ubo|turnip-bary|turnip-stretch] < frames

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#include "lifter/lift.h"

namespace fs = std::filesystem;
using namespace Lifter;

namespace {

bool ReadExact(void* dst, size_t bytes) {
    return std::fread(dst, 1, bytes, stdin) == bytes;
}

/// The program's stage from the bundle's file kind (ppo pixel, vpo vertex, cpo compute, hpo hull,
/// dpo domain, gpo geometry); a vertex program that writes LDS is a local shader, one that
/// stores to the ES ring an export shader.
Stage StageOf(const std::string& kind, std::span<const u32> code) {
    if (kind == "ppo") {
        return Stage::Fragment;
    }
    if (kind == "cpo") {
        return Stage::Compute;
    }
    if (kind == "hpo") {
        return Stage::Hull;
    }
    if (kind == "dpo") {
        return Stage::Domain;
    }
    if (kind == "gpo") {
        return Stage::Geometry;
    }
    bool lds_write = false, ring_store = false, pos = false, color = false, interp = false;
    for (const Inst& inst : Decode(code).insts) {
        lds_write |= inst.enc == Enc::Ds && (inst.op == Op::DS_WRITE_B32 || inst.op == Op::DS_WRITE2_B32);
        ring_store |= inst.enc == Enc::Mubuf && inst.glc && inst.slc;
        pos |= inst.enc == Enc::Exp && inst.target >= 12 && inst.target < 16;
        color |= inst.enc == Enc::Exp && inst.target < 10;
        interp |= inst.enc == Enc::Vintrp;
    }
    if (kind == "vpo") {
        return lds_write ? Stage::Local : ring_store ? Stage::Export : Stage::Vertex;
    }
    if (lds_write && !color && !pos) {
        return Stage::Local;
    }
    return color || interp ? Stage::Fragment : pos ? Stage::Vertex : Stage::Compute;
}

/// Options as PipelineCache's profile gives them on Turnip (and the stock Adreno driver): no
/// AMD extensions, storage buffer offsets in the push data (minStorageBufferOffsetAlignment
/// > 4), no image load/store with a lod, signed zero/inf/nan preserved.
Options AdrenoOptions(const std::string& profile) {
    Options opt;
    opt.buffer_offsets = true;
    opt.szinp_ok = true;
    opt.uniform_dword_layout = profile == "turnip-ubo";
    opt.khr_barycentric = profile == "turnip-bary";
    opt.manual_interpolation_all = true; // Android has no hardware interpolation pass
    opt.max_viewport_width = 16384;
    opt.max_viewport_height = 16384;
    return opt;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: lifter_lab <out dir> [--profile turnip|turnip-ubo|turnip-bary|turnip-stretch] < frames\n");
        return 2;
    }
    const fs::path out_dir = argv[1];
    std::string profile = "turnip";
    for (int i = 2; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--profile") == 0) {
            profile = argv[i + 1];
        }
    }
    fs::create_directories(out_dir);
    std::map<std::string, u32> declines;
    std::map<int, std::pair<u32, u32>> per_stage; // stage: {programs, lifted}
    u32 total = 0, lifted = 0;
    unsigned long long ns_total = 0, words = 0, dwords = 0;
    char magic[4];
    while (ReadExact(magic, 4)) {
        u64 hash = 0;
        char kind_raw[4] = {};
        u32 count = 0;
        if (std::memcmp(magic, "GCNP", 4) != 0 || !ReadExact(&hash, 8) || !ReadExact(kind_raw, 4) ||
            !ReadExact(&count, 4) || count > (1u << 22)) {
            std::fprintf(stderr, "bad frame\n");
            return 1;
        }
        std::vector<u32> code(count);
        if (!ReadExact(code.data(), size_t(count) * 4)) {
            std::fprintf(stderr, "short frame\n");
            return 1;
        }
        const std::string kind(kind_raw, strnlen(kind_raw, 4));
        Input in;
        in.discover = true;
        in.code = code;
        in.hash = hash;
        in.stage = StageOf(kind, code);
        in.opt = AdrenoOptions(profile);
        // Android's UI edge stretch (an output other than 16:9) on every hardware vertex shader.
        in.ui_edge_stretch = profile == "turnip-stretch" && (in.stage == Stage::Vertex || in.stage == Stage::Domain);
        in.num_user_sgprs = 16;
        in.num_input_vgprs = 3;
        for (u32 reg = 0; reg < 16; ++reg) {
            in.ud_push[reg] = s32(reg);
        }
        for (u32 i = 0; i < 32; ++i) {
            in.ps_inputs.push_back({u8(i), false, false, 0});
        }
        in.z_export_format = 9;
        in.mrtz_mask = 15;
        in.workgroup_size = {64, 1, 1};
        in.tess.ls_stride = 64;
        in.tess.hs_cp_stride = 64;
        in.tess.input_vertices = 3;
        in.tess.output_vertices = 3;
        in.tess.domain = 1;
        in.gs.in_vertices = 3;
        in.gs.output_vertices = 4;
        in.gs.invocations = 1;
        in.gs.out_primitive = 2;
        const auto t0 = std::chrono::steady_clock::now();
        Output out;
        try {
            out = Lift(in);
        } catch (const std::exception& e) {
            out.decline = std::string("exception: ") + e.what();
            out.spirv.clear();
        }
        ns_total += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        ++total;
        ++per_stage[int(in.stage)].first;
        if (!out.ok()) {
            ++declines[out.decline];
            continue;
        }
        ++lifted;
        ++per_stage[int(in.stage)].second;
        words += out.spirv.size();
        dwords += code.size();
        char name[64];
        std::snprintf(name, sizeof(name), "%016llx.%s.spv", (unsigned long long)hash, kind.c_str());
        std::ofstream(out_dir / name, std::ios::binary)
            .write(reinterpret_cast<const char*>(out.spirv.data()), std::streamsize(out.spirv.size() * 4));
    }
    std::printf("profile %s: %u programs, %u lifted in %.1f ms; %llu GCN dwords to %llu SPIR-V words\n",
                profile.c_str(), total, lifted, ns_total / 1e6, dwords, words);
    static const char* names[] = {"fragment", "vertex", "compute", "local", "export", "hull", "domain", "geometry"};
    for (const auto& [stage, counts] : per_stage) {
        std::printf("  %-8s %5u programs, %5u lifted\n", names[stage], counts.first, counts.second);
    }
    for (const auto& [why, n] : declines) {
        std::printf("  %5u declined: %s\n", n, why.c_str());
    }
    return 0;
}
