// Host test fake (tests/test_writetrack.cpp): the page manager's watcher counts and protection runs, without
// mprotect. protect_calls counts what the real one would pass to ApplyProtect (one per run of pages whose
// protection changes to the same permissions).
#pragma once
#include <cstddef>
#include <unordered_map>
#include "common/types.h"
#include "video_core/buffer_cache/region_definitions.h"

namespace VideoCore {
class PageManager {
public:
    mutable std::unordered_map<u64, int> writers, readers;
    mutable u64 protect_calls = 0;
    bool WriteProtected(u64 page) const {
        auto it = writers.find(page);
        return it != writers.end() && it->second > 0;
    }
    template <bool track, bool is_read = false>
    void UpdatePageWatchersForRegion(VAddr base_addr, RegionBits& mask) const {
        auto& counts = is_read ? readers : writers;
        const u64 base_page = base_addr >> TRACKER_PAGE_BITS;
        bool in_run = false;
        for (size_t p = 0; p < NUM_PAGES_PER_REGION; ++p) {
            bool changed = false;
            if (mask.Get(p)) {
                int& c = counts[base_page + p];
                if (track) {
                    changed = c++ == 0;
                } else if (c > 0) {
                    changed = --c == 0;
                }
            }
            if (changed && !in_run) {
                ++protect_calls;
            }
            in_run = changed;
        }
    }
};
} // namespace VideoCore
