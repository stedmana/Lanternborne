// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine gpu/shim/engine/gx_objects.h (S3-32, GX native path), the parts ported to Android so far:
// the upload pool's arena (ring constants, S3-28). The hooks that fill it are in bbport_lantern_hooks_gx_native.cpp.
#pragma once
#include <cstdint>

namespace BbEngine::GxObjects {
/// The hook at the upload pool's entry (0x26a9b50): the arena GX renames constant buffers and Map writes into.
void NoteUploadArena(std::uint64_t base, std::uint64_t bytes);
/// The upload arena, when the pool was made (false before).
bool UploadArena(std::uint64_t* base, std::uint64_t* bytes);
} // namespace BbEngine::GxObjects
