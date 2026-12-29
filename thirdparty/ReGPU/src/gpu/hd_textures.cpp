#include "gpu/hd_textures.h"

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include <dxgi1_4.h>
#include <windows.h>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <regpu/regpu.h>

#include "gpu/regs.h"
#include "gpu/texture.h"
#include "live_switch.h"
#include "log.h"
#include "memory.h"

using Microsoft::WRL::ComPtr;

namespace hd
{
struct Entry
{
    uint64_t hash = 0, offset = 0;
    uint32_t packed = 0, whole = 0, algorithm = 0;
    int place = -1; // the one place it belongs to; -1 none or several
    enum State : uint32_t { Idle, Asked, Ready, Failed };
    std::atomic<uint32_t> state{ Idle };
    std::atomic<uint64_t> lastUsed{ 0 };
    // Written by a loading thread before `state` says Ready; after that only the renderer's side (Use, Trim) touches them.
    ComPtr<ID3D12Resource> resource;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t bytes = 0;
};
}

namespace
{
using hd::Entry;

constexpr int kThreads = 3;
constexpr uint64_t kKeepFrames = 600; // a version used this recently stays, over budget or not

std::atomic<bool> g_started{ false }, g_on{ true };
std::filesystem::path g_pack;
ComPtr<ID3D12Device> g_device;
std::unordered_map<uint64_t, Entry> g_entries; // not changed after Start: entries keep their address
std::vector<std::string> g_places;
std::vector<std::vector<Entry*>> g_placeEntries;
uint64_t g_budget = 3ull << 30;

std::mutex g_mutex; // the queues below
std::condition_variable g_wake;
std::vector<Entry*> g_asked;   // to be drawn now: the latest first
std::deque<Entry*> g_ahead;    // the rest of the place
int g_place = -1, g_nextPlace = -1, g_nextPlaceHits = 0;
std::atomic<uint64_t> g_loadedBytes{ 0 };
std::atomic<uint32_t> g_loadedCount{ 0 }, g_failed{ 0 }, g_matched{ 0 }, g_looked{ 0 };
std::atomic<uint64_t> g_frame{ 0 };

// Windows' Compression API (cabinet.dll), found at run time: Wine has no decompressor there, and the game must still start.
struct CompressionApi
{
    BOOL(WINAPI* create)(DWORD, void*, void**) = nullptr;
    BOOL(WINAPI* decompress)(void*, const void*, SIZE_T, void*, SIZE_T, SIZE_T*) = nullptr;
    CompressionApi()
    {
        if (HMODULE m = LoadLibraryExW(L"cabinet.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        {
            create = reinterpret_cast<decltype(create)>(reinterpret_cast<void*>(GetProcAddress(m, "CreateDecompressor")));
            decompress = reinterpret_cast<decltype(decompress)>(reinterpret_cast<void*>(GetProcAddress(m, "Decompress")));
        }
    }
    bool There() const { return create && decompress; }
};
const CompressionApi& Compression()
{
    static const CompressionApi api;
    return api;
}

struct Reader
{
    std::ifstream file{ g_pack, std::ios::binary };
    std::unordered_map<uint32_t, void*> decompressors;
    std::vector<uint8_t> packed;

    bool Read(uint64_t offset, uint32_t packedSize, uint32_t whole, uint32_t algorithm, std::vector<uint8_t>& out)
    {
        std::vector<uint8_t>& raw = algorithm ? packed : out;
        raw.resize(packedSize);
        file.clear();
        file.seekg(std::streamoff(offset));
        if (!file.read(reinterpret_cast<char*>(raw.data()), std::streamsize(raw.size())))
            return false;
        if (!algorithm)
            return packedSize == whole;
        if (!Compression().There())
            return false;
        void*& d = decompressors[algorithm];
        if (!d && !Compression().create(algorithm, nullptr, &d))
        {
            d = nullptr;
            return false;
        }
        out.resize(whole);
        SIZE_T got = 0;
        return Compression().decompress(d, packed.data(), packed.size(), out.data(), out.size(), &got) && got == whole;
    }
};

// A .dds file of the pack: a 2D texture, block compressed or 8-bit RGBA.
struct Dds
{
    uint32_t width = 0, height = 0, mips = 1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    size_t data = 128;
};
bool ParseDds(const std::vector<uint8_t>& file, Dds& out)
{
    const auto u32 = [&](size_t at) {
        uint32_t v = 0;
        if (at + 4 <= file.size())
            memcpy(&v, file.data() + at, 4);
        return v;
    };
    if (file.size() < 128 || memcmp(file.data(), "DDS ", 4) != 0 || u32(112)) // caps2: a cube or a volume
        return false;
    out.height = u32(12);
    out.width = u32(16);
    out.mips = std::max(1u, u32(28));
    const bool named = (u32(80) & 4) != 0;
    if (named && !memcmp(&file[84], "DXT1", 4))
        out.format = DXGI_FORMAT_BC1_UNORM;
    else if (named && !memcmp(&file[84], "DXT3", 4))
        out.format = DXGI_FORMAT_BC2_UNORM;
    else if (named && !memcmp(&file[84], "DXT5", 4))
        out.format = DXGI_FORMAT_BC3_UNORM;
    else if (named && !memcmp(&file[84], "ATI1", 4))
        out.format = DXGI_FORMAT_BC4_UNORM;
    else if (named && !memcmp(&file[84], "ATI2", 4))
        out.format = DXGI_FORMAT_BC5_UNORM;
    else if (named && !memcmp(&file[84], "DX10", 4) && file.size() > 148 && u32(132) == 3 && u32(140) <= 1)
    {
        out.data = 148;
        switch (u32(128))
        {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM: out.format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM: out.format = DXGI_FORMAT_BC1_UNORM; break;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM: out.format = DXGI_FORMAT_BC2_UNORM; break;
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM: out.format = DXGI_FORMAT_BC3_UNORM; break;
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM: out.format = DXGI_FORMAT_BC4_UNORM; break;
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM: out.format = DXGI_FORMAT_BC5_UNORM; break;
        default: break;
        }
    }
    uint32_t full = 1;
    while (std::max(out.width, out.height) >> full)
        full++;
    const bool blocks = out.format != DXGI_FORMAT_R8G8B8A8_UNORM;
    return out.format != DXGI_FORMAT_UNKNOWN && out.width && out.height && out.width <= 16384 && out.height <= 16384 && out.mips <= full &&
        (!blocks || (out.width % 4 == 0 && out.height % 4 == 0));
}

struct Loader
{
    Reader reader;
    std::vector<uint8_t> file;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> upload;
    uint8_t* mapped = nullptr;
    uint64_t uploadSize = 0, fenceValue = 0;

    bool Init()
    {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        return SUCCEEDED(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
            SUCCEEDED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator))) &&
            SUCCEEDED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) &&
            SUCCEEDED(list->Close()) && SUCCEEDED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }

    bool Upload(uint64_t bytes)
    {
        if (bytes <= uploadSize)
            return true;
        upload.Reset();
        uploadSize = 0;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = std::max<uint64_t>(bytes, 24ull << 20);
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RANGE none{};
        if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))) ||
            FAILED(upload->Map(0, &none, reinterpret_cast<void**>(&mapped))))
            return false;
        uploadSize = bd.Width;
        return true;
    }

    // Null on success, else what went wrong.
    const char* Load(Entry& e)
    {
        if (!reader.Read(e.offset, e.packed, e.whole, e.algorithm, file))
            return "not read or unpacked";
        Dds dds;
        if (!ParseDds(file, dds))
            return "not a 2D .dds this knows";
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = dds.width;
        td.Height = dds.height;
        td.DepthOrArraySize = 1;
        td.MipLevels = UINT16(dds.mips);
        td.Format = dds.format;
        td.SampleDesc.Count = 1;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT at[15];
        UINT rows[15];
        UINT64 rowBytes[15], total = 0;
        g_device->GetCopyableFootprints(&td, 0, dds.mips, 0, at, rows, rowBytes, &total);
        size_t need = dds.data;
        for (uint32_t m = 0; m < dds.mips; m++)
            need += size_t(rowBytes[m]) * rows[m];
        if (file.size() < need)
            return "shorter than its levels";
        if (!Upload(total))
            return "no upload memory";
        // Common: a copy queue's writes and then the shaders' reads promote it without barriers.
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> texture;
        if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture))))
            return "no video memory";
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)))
            return "no command list";
        const uint8_t* from = file.data() + dds.data;
        for (uint32_t m = 0; m < dds.mips; m++)
        {
            for (UINT r = 0; r < rows[m]; r++, from += rowBytes[m])
                memcpy(mapped + at[m].Offset + uint64_t(r) * at[m].Footprint.RowPitch, from, size_t(rowBytes[m]));
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = texture.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = m;
            src.pResource = upload.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = at[m];
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        if (FAILED(list->Close()))
            return "the copy was refused";
        ID3D12CommandList* lists[] = { list.Get() };
        queue->ExecuteCommandLists(1, lists);
        // (A null event: waits here. The device removed: the fence jumps to its end value, and the renderer reports it.)
        if (FAILED(queue->Signal(fence.Get(), ++fenceValue)) || FAILED(fence->SetEventOnCompletion(fenceValue, nullptr)))
            return "the copy was lost";
        e.format = dds.format;
        e.bytes = g_device->GetResourceAllocationInfo(0, 1, &td).SizeInBytes;
        e.resource = std::move(texture);
        return nullptr;
    }
};

void LoadThread()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"HD textures");
    Loader loader;
    if (!loader.Init())
    {
        Log("hd textures: no copy queue: off");
        g_on = false;
        return;
    }
    for (;;)
    {
        Entry* e = nullptr;
        {
            std::unique_lock lock(g_mutex);
            const auto ahead = [] { return !g_ahead.empty() && g_loadedBytes.load(std::memory_order_relaxed) < g_budget; };
            g_wake.wait(lock, [&] { return !g_asked.empty() || ahead(); });
            if (!g_asked.empty())
            {
                e = g_asked.back();
                g_asked.pop_back();
            }
            else
            {
                e = g_ahead.front();
                g_ahead.pop_front();
                uint32_t idle = Entry::Idle;
                if (!e->state.compare_exchange_strong(idle, Entry::Asked))
                    continue; // there, or on its way
            }
        }
        const char* wrong;
        try
        {
            wrong = loader.Load(*e);
        }
        catch (const std::bad_alloc&)
        {
            wrong = "no memory";
        }
        if (wrong)
        {
            if (g_failed.fetch_add(1) < 8)
                Log("hd textures: %016llX: %s", (unsigned long long)e->hash, wrong);
            e->state.store(Entry::Failed, std::memory_order_release);
            continue;
        }
        g_loadedBytes += e->bytes;
        g_loadedCount++;
        e->lastUsed.store(g_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
        e->state.store(Entry::Ready, std::memory_order_release);
    }
}

// A texture of one place only was drawn: a few in a row from a new place, and the rest of it is loaded ahead.
void SeenPlace(int place)
{
    std::lock_guard lock(g_mutex);
    if (place == g_place)
    {
        g_nextPlaceHits = 0;
        return;
    }
    g_nextPlaceHits = place == g_nextPlace ? g_nextPlaceHits + 1 : 1;
    g_nextPlace = place;
    if (g_nextPlaceHits < 4)
        return;
    g_place = place;
    g_nextPlaceHits = 0;
    g_ahead.assign(g_placeEntries[size_t(place)].begin(), g_placeEntries[size_t(place)].end());
    Log("hd textures: %s: %zu textures", g_places[size_t(place)].c_str(), g_ahead.size());
    g_wake.notify_all();
}
}

bool hd::Start(ID3D12Device* device, const std::filesystem::path& pack)
{
    if (g_started || pack.empty())
        return g_started;
    std::ifstream in(pack, std::ios::binary | std::ios::ate);
    if (!in)
        return false;
    const uint64_t size = uint64_t(in.tellg());
    in.seekg(0);
    struct Item
    {
        uint64_t hash, offset;
        uint32_t packed, whole, kind, algorithm;
    };
    static_assert(sizeof(Item) == 32);
    char magic[8]{};
    uint32_t head[2]{};
    in.read(magic, sizeof magic);
    in.read(reinterpret_cast<char*>(head), sizeof head);
    std::vector<Item> items;
    if (in && memcmp(magic, "PGR4HDP1", sizeof magic) == 0 && head[0] && head[0] <= size / sizeof(Item))
    {
        items.resize(head[0]);
        in.read(reinterpret_cast<char*>(items.data()), std::streamsize(items.size() * sizeof(Item)));
    }
    const bool whole = in && !items.empty() &&
        std::all_of(items.begin(), items.end(), [&](const Item& i) { return i.offset <= size && i.packed <= size - i.offset && i.whole <= 512u << 20; });
    if (!whole)
    {
        Log("hd textures: %s isn't a whole pack: off", pack.string().c_str());
        return false;
    }
    if (!Compression().There() && std::any_of(items.begin(), items.end(), [](const Item& i) { return i.algorithm != 0; }))
    {
        Log("hd textures: this Windows can't unpack them: off");
        return false;
    }
    g_pack = pack;
    g_device = device;
    // Made for shaders of the pack's own game (rain drops, scratches and frost on the cars): the title's shaders keep the title's.
    constexpr uint64_t kNotOurs[] = { 0x320A02826343FE4Bull, 0xA8F8B1ADE995A485ull, 0xBBF69F56E74D0D9Full };
    const Item* places = nullptr;
    for (const Item& i : items)
    {
        if (i.kind == 2)
            places = &i;
        if (i.kind != 0 || std::find(std::begin(kNotOurs), std::end(kNotOurs), i.hash) != std::end(kNotOurs))
            continue;
        Entry& e = g_entries[i.hash];
        e.hash = i.hash;
        e.offset = i.offset;
        e.packed = i.packed;
        e.whole = i.whole;
        e.algorithm = i.algorithm;
    }
    if (places)
    {
        Reader reader;
        std::vector<uint8_t> text;
        if (reader.Read(places->offset, places->packed, places->whole, places->algorithm, text))
        {
            std::unordered_map<std::string, int> index;
            std::unordered_map<Entry*, int> times;
            const char* p = reinterpret_cast<const char*>(text.data());
            const char* const end = p + text.size();
            while (p < end)
            {
                const char* line = p;
                const char* stop = std::find(p, end, '\n');
                p = stop < end ? stop + 1 : end;
                while (stop > line && stop[-1] == '\r')
                    stop--;
                uint64_t hash = 0;
                if (stop - line < 18 || line[16] != '\t' || std::from_chars(line, line + 16, hash, 16).ptr != line + 16)
                    continue;
                const auto it = g_entries.find(hash);
                if (it == g_entries.end())
                    continue;
                const auto [place, added] = index.emplace(std::string(line + 17, stop), int(g_places.size()));
                if (added)
                {
                    g_places.push_back(place->first);
                    g_placeEntries.emplace_back();
                }
                g_placeEntries[size_t(place->second)].push_back(&it->second);
                // ("*Cars" and the like: common to every place, they tell none.)
                it->second.place = ++times[&it->second] == 1 && place->first[0] != '*' ? place->second : -1;
            }
        }
        for (size_t i = 0; i < g_places.size(); i++)
            if (g_places[i][0] == '*')
                g_ahead.insert(g_ahead.end(), g_placeEntries[i].begin(), g_placeEntries[i].end());
    }
    // A quarter of the video memory Windows gives the game, at most 3 GB (the largest place takes 1.8).
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter3> adapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
        SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) && info.Budget)
        g_budget = std::min(g_budget, info.Budget / 4);
    if (const char* s = getenv("REGPU_HD_BUDGET_MB"))
        g_budget = strtoull(s, nullptr, 10) << 20;
    Log("hd textures: %zu in %s, %zu places, up to %llu MB", g_entries.size(), pack.string().c_str(), g_places.size(), (unsigned long long)(g_budget >> 20));
    for (int i = 0; i < kThreads; i++)
        std::thread(LoadThread).detach();
    g_started = true;
    return true;
}

bool hd::On()
{
    static LiveSwitch off("REGPU_NO_HD_TEXTURES"); // A/B
    return g_started.load(std::memory_order_relaxed) && g_on.load(std::memory_order_relaxed) && !off;
}

void regpu::SetHdTextures(bool on) { g_on = on; }

int regpu::ToggleHdTextures()
{
    if (!g_started)
        return -1;
    g_on = !g_on;
    return g_on ? 1 : 0;
}

hd::Entry* hd::Find(const TextureFetch& fetch)
{
    // Pictures only: block compressed or 8888 (PGR4's riders' bones are 16-bit float textures, new ones every frame).
    const uint32_t kind = TextureBCKind(fetch.Format());
    const size_t bytes = (kind >= 1 && kind <= 5) || fetch.Format() == 6 ? TextureBaseExtent(fetch) : 0;
    if (!bytes)
        return nullptr;
    g_looked++;
    const uint64_t hash = XXH3_64bits(GuestPtr<uint8_t>(GpuPhysToGuest(fetch.Address())), bytes) ^
        (uint64_t(fetch.Width()) << 48 | uint64_t(fetch.Height()) << 32 | uint64_t(fetch.Format()) << 24);
    const auto it = g_entries.find(hash);
    static const bool trace = getenv("REGPU_TRACE_HD") != nullptr; // every lookup, for finding what a pack misses
    if (trace)
        Log("hd lookup: %016llX %08X %s %ux%u pitch %u tiled %d packed %d mips %u, %zu bytes: %s", (unsigned long long)hash, fetch.Address(), TextureFormatName(fetch.Format()),
            fetch.Width(), fetch.Height(), fetch.Pitch(), int(fetch.Tiled()), int(fetch.dwords[5] >> 11 & 1), fetch.MipMaxLevel(), bytes, it == g_entries.end() ? "no" : "yes");
    if (it == g_entries.end())
        return nullptr;
    g_matched++;
    if (it->second.place >= 0)
        SeenPlace(it->second.place);
    return &it->second;
}

ID3D12Resource* hd::Use(Entry& e, uint64_t frame, DXGI_FORMAT& format)
{
    const uint32_t state = e.state.load(std::memory_order_acquire);
    if (state == Entry::Ready)
    {
        e.lastUsed.store(frame, std::memory_order_relaxed);
        format = e.format;
        return e.resource.Get();
    }
    uint32_t idle = Entry::Idle;
    if (state == Entry::Idle && e.state.compare_exchange_strong(idle, Entry::Asked))
    {
        std::lock_guard lock(g_mutex);
        g_asked.push_back(&e);
        g_wake.notify_one();
    }
    return nullptr;
}

void hd::Trim(uint64_t frame, std::vector<ComPtr<ID3D12Resource>>& garbage)
{
    g_frame.store(frame, std::memory_order_relaxed);
    if (!g_started || g_loadedBytes <= g_budget)
        return;
    std::vector<Entry*> old;
    for (auto& [hash, e] : g_entries)
        if (e.state.load(std::memory_order_acquire) == Entry::Ready && e.lastUsed + kKeepFrames < frame)
            old.push_back(&e);
    std::sort(old.begin(), old.end(), [](const Entry* a, const Entry* b) { return a->lastUsed < b->lastUsed; });
    // A little under, so that a place still loading doesn't bring this back every time.
    const uint64_t target = g_budget - g_budget / 8;
    for (Entry* e : old)
    {
        if (g_loadedBytes <= target)
            break;
        garbage.push_back(std::move(e->resource));
        g_loadedBytes -= e->bytes;
        g_loadedCount--;
        e->state.store(Entry::Idle, std::memory_order_release);
    }
    std::lock_guard lock(g_mutex); // (a thread between its check and its wait would miss the call)
    g_wake.notify_all();
}

void hd::LogState()
{
    if (!g_started)
        return;
    std::lock_guard lock(g_mutex);
    Log("hd textures: %s, %u loaded, %llu MB; %u of %u textures looked up are in the pack; %zu asked for, %zu ahead, %u failed", On() ? "on" : "off", g_loadedCount.load(),
        (unsigned long long)(g_loadedBytes >> 20), g_matched.load(), g_looked.load(), g_asked.size(), g_ahead.size(), g_failed.load());
}
