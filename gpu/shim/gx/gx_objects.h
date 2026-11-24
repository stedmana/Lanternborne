// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine gpu/shim/engine/gx_objects.h (S3-32, GX native path), the parts ported to Android so far:
// the upload pool's arena (ring constants, S3-28) and the object table's interface the trace uses (the objects
// themselves come with their creators' hooks). The hooks are in bbport_lantern_hooks_gx_native.cpp.
#pragma once
#include <cstdint>

namespace BbEngine::GxObjects {
enum Kind : std::uint8_t {
    Buffer,
    Texture2D,
    Texture3D,
    DepthView,
    TargetView,
    ResourceView,
    AccessView,
    Shader,
    BlendState,
    DepthState,
    RasterState,
    SamplerState,
    kKinds
};

struct Object {
    Kind kind = Buffer;
    std::uint8_t creator = 0;
    bool live = false;
    std::uint32_t generation = 0;
    std::uint64_t source = 0;
    std::uint32_t description[16]{};
};

/// The object table is kept (BB_GX_OBJECTS=1 or BB_GX_TEXTURES=1, with the creators' hooks installed).
bool On();
/// The object made at `address` (live or released), false when no hooked creator made one there.
bool Find(std::uint64_t address, Object* out);
/// At GX's draws and dispatches (the method hooks): the objects bound in the pending state are checked against the
/// table (counted: unknown, of another kind, released).
void CheckDraw(std::uint64_t pending);
void CheckDispatch(std::uint64_t pending);
/// The tallies (printed by the trace's report, or every 30 s at the methods without the trace).
void Report();

/// The hook at the upload pool's entry (0x26a9b50): the arena GX renames constant buffers and Map writes into.
void NoteUploadArena(std::uint64_t base, std::uint64_t bytes);
/// The upload arena, when the pool was made (false before).
bool UploadArena(std::uint64_t* base, std::uint64_t* bytes);
} // namespace BbEngine::GxObjects
