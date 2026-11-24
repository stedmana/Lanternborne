// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S5-2, start/gpu_cache_stamp.h + main.cpp ResetStaleGpuCache, adapted): the pipeline
// cache's compiler stamp. The engine's identity is a hash of the shader compiler's sources made at build time
// (gpu/cmake/gpu_cache_id.cmake -> BB_GPU_CACHE_ID); the cache folder keeps the identity it was built with in
// gpu-cache.id.
//
// Lantern recompiles a cache stamped by another compiler from the stored shader states before the game starts
// (bb-shader-lab --recompile-cache). Android has no shader lab yet, so here:
//  - a cache whose hand-bumped versions still match (PipelineCache::WarmUp loads it) but whose stamp is another
//    compiler's is used as before, and gpu-cache.rebuild records the change ("<old> -> <new>") for the offline
//    recompile to come (the hand-off: a recompile service reads the marker and the .bbs states that
//    BB_SHADER_STATES=1 keeps, rebuilds the records, then deletes the marker);
//  - a cache whose versions do not match cannot be loaded: it is cleared as before, unless
//    BB_GPU_CACHE_KEEP_STALE=1, which moves its files to <cache>.stale/ (one generation, with gpu-cache.rebuild)
//    instead, for that recompile. Off by default: nothing on the phone reads them yet, and they take space.
#pragma once

#include <filesystem>
#include <string>

namespace GpuCacheIdentity {

/// "gpu <16 hex>", or empty when the build did not make one (then nothing is stamped or compared).
std::string Identity();

/// The cache in `folder` is used as it is: stamps a cache without a stamp; a stamp of another compiler is
/// recorded in gpu-cache.rebuild and replaced. Nothing for an empty folder (the archive cache).
void Used(const std::filesystem::path& folder);

/// The cache in `folder` was just cleared and starts again: stamps it with this compiler.
void Started(const std::filesystem::path& folder);

/// BB_GPU_CACHE_KEEP_STALE=1 (read once). Off by default.
bool KeepStale();

/// Before the cache in `folder` is cleared (its versions do not match): with KeepStale(), its regular files
/// move to <folder>.stale/ (the previous stale set is removed first) with a gpu-cache.rebuild naming `why`.
/// True when they moved (the clear then has nothing left to remove).
bool MoveAside(const std::filesystem::path& folder, const std::string& why);

} // namespace GpuCacheIdentity
