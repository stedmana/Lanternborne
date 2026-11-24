// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine gpu/shim/engine/gx_objects.cpp (S3-32), Android port; see gx_objects.h. The object table
// arrives with its creators' hooks: until then it is never on.
#include "gx/gx_objects.h"

#include <atomic>

namespace BbEngine::GxObjects {
namespace {
using u64 = std::uint64_t;
std::atomic<u64> g_arena_base{0}, g_arena_bytes{0};
} // namespace

bool On() {
    return false;
}

bool Find(std::uint64_t, Object*) {
    return false;
}

void CheckDraw(std::uint64_t) {}

void CheckDispatch(std::uint64_t) {}

void Report() {}

void NoteUploadArena(std::uint64_t base, std::uint64_t bytes) {
    g_arena_base.store(base, std::memory_order_relaxed);
    g_arena_bytes.store(bytes, std::memory_order_release);
}

bool UploadArena(std::uint64_t* base, std::uint64_t* bytes) {
    *bytes = g_arena_bytes.load(std::memory_order_acquire);
    *base = g_arena_base.load(std::memory_order_relaxed);
    return *bytes != 0;
}
} // namespace BbEngine::GxObjects
