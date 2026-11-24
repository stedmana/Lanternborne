// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: see gpu_cache_identity.h.
#include "video_core/renderer_vulkan/gpu_cache_identity.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

#if __has_include("gpu_cache_id.h")
#include "gpu_cache_id.h"
#endif

namespace GpuCacheIdentity {

namespace {
constexpr const char* StampName = "gpu-cache.id";
constexpr const char* MarkerName = "gpu-cache.rebuild";

std::string ReadLine(const std::filesystem::path& path) {
    std::ifstream file{path};
    std::string line;
    if (file) {
        std::getline(file, line);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
    }
    return line;
}

/// Writes `text` whole (a temporary file renamed into place). False on failure (logged).
bool WriteFile(const std::filesystem::path& path, const std::string& text) {
    auto temporary = path;
    temporary += ".tmp";
    {
        std::ofstream file{temporary, std::ios::binary | std::ios::trunc};
        file << text;
        file.flush();
        if (!file) {
            std::printf("GPU cache: cannot write %s\n", temporary.string().c_str());
            return false;
        }
    }
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    if (error) {
        std::printf("GPU cache: cannot write %s: %s\n", path.string().c_str(), error.message().c_str());
        std::filesystem::remove(temporary, error);
        return false;
    }
    return true;
}
} // namespace

std::string Identity() {
#ifdef BB_GPU_CACHE_ID
    return BB_GPU_CACHE_ID;
#else
    return {};
#endif
}

void Used(const std::filesystem::path& folder) {
    const std::string identity = Identity();
    if (folder.empty() || identity.empty()) {
        return;
    }
    const std::string stamped = ReadLine(folder / StampName);
    if (stamped == identity) {
        return;
    }
    if (!stamped.empty()) {
        // Another compiler built these records and the hand-bumped versions say they still load. Lantern
        // would recompile them now; Android keeps them and leaves the change for an offline recompile.
        const std::string change = stamped + " -> " + identity + "\n";
        std::string earlier;
        if (std::ifstream marker{folder / MarkerName}; marker) {
            std::ostringstream text;
            text << marker.rdbuf();
            earlier = text.str();
        }
        WriteFile(folder / MarkerName, earlier + change);
        std::printf("GPU cache: the shader compiler changed since this cache was built (%s, now %s); it is "
                    "kept as it is (no recompile on Android yet; marked in %s)\n",
                    stamped.c_str(), identity.c_str(), MarkerName);
        std::fflush(stdout);
    }
    WriteFile(folder / StampName, identity + "\n");
}

void Started(const std::filesystem::path& folder) {
    const std::string identity = Identity();
    if (folder.empty() || identity.empty()) {
        return;
    }
    WriteFile(folder / StampName, identity + "\n");
}

bool KeepStale() {
    static const bool keep = [] {
        const char* env = std::getenv("BB_GPU_CACHE_KEEP_STALE");
        return env && env[0] == '1';
    }();
    return keep;
}

bool MoveAside(const std::filesystem::path& folder, const std::string& why) {
    if (folder.empty() || !KeepStale()) {
        return false;
    }
    std::error_code error;
    auto stale = folder;
    stale += ".stale";
    std::filesystem::remove_all(stale, error);
    if (error || !std::filesystem::create_directories(stale, error) || error) {
        std::printf("GPU cache: cannot make %s; the old cache is cleared instead\n", stale.string().c_str());
        std::fflush(stdout);
        return false;
    }
    const std::string stamped = ReadLine(folder / StampName);
    unsigned moved = 0, failed = 0;
    for (const auto& entry : std::filesystem::directory_iterator(folder, error)) {
        std::error_code entry_error;
        if (!entry.is_regular_file(entry_error)) {
            continue;
        }
        std::filesystem::rename(entry.path(), stale / entry.path().filename(), entry_error);
        entry_error ? ++failed : ++moved;
    }
    WriteFile(stale / MarkerName, (stamped.empty() ? std::string{"unstamped"} : stamped) + " -> " +
                                      (Identity().empty() ? std::string{"unknown"} : Identity()) + " (" + why +
                                      ")\n");
    std::printf("GPU cache: the old cache (%s) is kept in %s for a recompile (%u files, %u could not be "
                "moved; BB_GPU_CACHE_KEEP_STALE=1)\n",
                why.c_str(), stale.string().c_str(), moved, failed);
    std::fflush(stdout);
    return true;
}

} // namespace GpuCacheIdentity
