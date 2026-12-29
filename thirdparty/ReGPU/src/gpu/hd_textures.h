#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

struct TextureFetch;

// Replacement textures from a pack file (Config::hdPack): sharper versions of the title's own, found by the content of the
// guest texture. They are read, unpacked and copied to video memory by threads of their own on a copy queue; until one is
// there the title's own texture is drawn, so nothing waits. The pack's index may name the places (levels) each texture
// belongs to: once a place is recognised the rest of its textures come ahead of being drawn.
//
// The pack ("PGR4HDP1", little endian): a u32 count, a u32 0, then per entry u64 hash, u64 offset, u32 packed size, u32 size,
// u32 kind (0 a .dds file, 1 a normal map (unused here), 2 the places: lines of "<hash><tab><place>") and u32 compression (0
// stored, else a COMPRESS_ALGORITHM_* of Windows' Compression API). A texture's hash is the XXH3 of its base level's guest
// bytes, xor its width << 48, height << 32 and format << 24. The layout and the hash are those of the packs made for PGR4 2026.
namespace hd
{
struct Entry;

// Reads the pack's index and starts the threads. False (with a line in the log) if it isn't a pack.
bool Start(ID3D12Device* device, const std::filesystem::path& pack);
// Used at all now: a pack is there and the option is on (regpu::SetHdTextures).
bool On();
// The pack's version of the texture this fetch reads (from guest memory as it is now), or null.
Entry* Find(const TextureFetch& fetch);
// The version's resource, usable as a shader resource without a barrier; null (and it is asked for) while it isn't loaded.
ID3D12Resource* Use(Entry& entry, uint64_t frame, DXGI_FORMAT& format);
// Lets go of the versions unused for longest once they pass the budget, into `garbage` (released when the GPU is done).
void Trim(uint64_t frame, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& garbage);
// One line for the log: what is loaded, asked for and matched.
void LogState();
}
