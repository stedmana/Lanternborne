// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine gpu/shim/engine/gx_objects.h (S3-32 stage 4, GX native path), Android port. GX (FromSoftware's
// Direct3D 11-shaped layer over Gnm) makes every buffer, texture, view and shader through creators the hooks watch
// (bbport_lantern_hooks_gx_native.cpp: native hook slots), so the objects bound at a draw can be told by their address:
// - BB_GX_OBJECTS=1: the table is kept and checked at GX's draws (with the method hooks), with a report;
// - BB_GX_TEXTURES=1: also the texture cache widens an image request at a GX texture's address to the texture's
//   full mips and layers from its description (TextureCache::FindImage), so one image holds the texture instead of
//   one per mip range (Lantern: images created 3,927 -> 3,578, expanded 49 -> 5). Depth targets are widened too;
//   multisampled images are not.
// Not ported: Lantern's held images (a texture object serving its image past the search, LANTERN_GX_TEXTURES=1's
// second slice and =2's check), sealed buffers, the vertex and constant censuses, GX_BUFFERS (see the progress notes).
#pragma once
#include <cstddef>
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

/// GX's device creators (Lantern kCreators). They all return 0 on success and the object at [out].
struct Creator {
    const char* name;
    std::uint64_t offset;
    Kind kind;
    std::uint32_t description_bytes;
};
constexpr std::size_t kCreatorCount = 13;
extern const Creator kCreators[kCreatorCount];
/// YEBIS's own texture creators (description in rcx, the texture at [r9], its memory at +0x98).
constexpr std::size_t kYebisCreatorCount = 2;
extern const std::uint64_t kYebisCreators[kYebisCreatorCount];
/// The objects' vtables and their complete and deleting destructors (Lantern hooks the vtable slots; Android has an
/// entry slot on each destructor).
struct Vtable {
    std::uint64_t offset, complete, deleting;
    Kind kind;
};
constexpr std::size_t kVtableCount = 7;
extern const Vtable kVtables[kVtableCount];

/// Before the hooks: the table (`textures`: the texture cache widens to GX textures; `reports`: a report every 30 s
/// from GX's draws, when the trace does not print it).
void Start(bool textures, bool reports);
/// The object table is kept (the creators' hooks installed).
bool On();
/// After a creator returned (`result`; `out` its object pointer's place, `description` its third argument,
/// `init_data` its fourth: CreateBuffer's initial data).
void NoteCreated(std::size_t creator, std::int64_t result, std::uint64_t out, std::uint64_t description, std::uint64_t init_data);
void NoteYebisCreated(std::size_t creator, std::int64_t result, std::uint64_t out, std::uint64_t description);
/// After the swap chain's creator (0x26d5e90) returned for `chain`: its display buffers are textures too.
void NoteSwapChain(std::uint64_t chain, std::int64_t result);
/// At an object's destructor (`vtable`: its index in kVtables).
void NoteRelease(std::size_t vtable, std::uint64_t object);

/// The object made at `address` (live or released), false when no hooked creator made one there.
bool Find(std::uint64_t address, Object* out);
/// At GX's draws and dispatches (the method hooks): the objects bound in the pending state are checked against the
/// table (counted: unknown, of another kind, released); state objects are learnt from their first bind.
void CheckDraw(std::uint64_t pending);
void CheckDispatch(std::uint64_t pending);
/// The tallies (printed by the trace's report, or every 30 s at GX's draws without the trace: ReportNow).
void Report();
void ReportNow();

/// BB_GX_TEXTURES: the texture cache widens requests at a texture's address.
bool TexturesOwned();
struct TextureExtent {
    std::uint32_t width = 0, height = 0, levels = 0, layers = 0;
    bool volume = false;
    std::uint64_t room = 0; ///< bytes up to the next GX resource
};
/// The GX texture whose memory starts at `address`.
bool TextureAt(std::uint64_t address, TextureExtent* out);
enum WidenResult { Widened, WidenTooLarge, WidenOtherLayout, WidenOtherSize, kWidenResults };
void NoteWiden(WidenResult result);
/// The texture cache's lookups against the GX resources (BB_GX_OBJECTS: statistics).
void NoteImage(std::uint64_t address, std::uint32_t bytes, std::uint64_t uid, std::uint32_t width, std::uint32_t height,
               std::uint32_t format);

/// bbport (GX records): moves when an object's address is made again (a creator at an address that held an object, a
/// state object learnt with another description).
std::uint64_t Epoch();
/// A buffer object's version: moves when GX makes, updates (TouchBuffer, from the buffer-update hooks) or releases it.
std::uint32_t BufferVersion(std::uint64_t object);
void TouchBuffer(std::uint64_t object);

/// The hook at the upload pool's entry (0x26a9b50): the arena GX renames constant buffers and Map writes into.
void NoteUploadArena(std::uint64_t base, std::uint64_t bytes);
/// The upload arena, when the pool was made (false before).
bool UploadArena(std::uint64_t* base, std::uint64_t* bytes);
} // namespace BbEngine::GxObjects
