// ReGPU (thirdparty/ReGPU): the game's settings as its Config, the runtime's memory and guest threads
// as its Host, then the GPU starts.
#include <regpu/regpu.h>

#include <windows.h>

#include <atomic>
#include <string>
#include <thread>

#include "gpu/boot_screen.h"
#include "gpu/pipeline_seed.h"
#include "gpu/static_shaders.h"
#include "kernel/runtime.h"
#include "kernel/thread.h"
#include "log.h"
#include "memory.h"
#include "settings.h"

void LogAllHostThreadStacks(const char* why); // hang.cpp
std::string CurrentHostStack(int maxFrames);  // crash.cpp
void SpikeDump(double ms);                    // kernel/thread.cpp
bool KeyBound(int vk);                        // kernel/imports_xam.cpp

namespace
{
// The window title: "Project Gotham Racing 4 - ReGPU - <fps> FPS" (as Forza Horizon ReImagined shows it), updated once a
// second. The renderer only counts frames (onSwap); a thread of its own sets the title, so a window message never
// holds up a frame.
constexpr const wchar_t* kTitle = L"Project Gotham Racing 4 - ReGPU";
std::atomic<uint64_t> g_swaps{ 0 };

// T: the HD textures off and on; F: FXAA; to compare them. For this run only: the settings aren't changed, so they are back
// at the next start. A high tone says on, a low one off (the difference can be hard to see, and in a headset nothing else
// tells). On a monitor only with the game in front; in a headset its window often hasn't the focus (as F8).
bool ComparePressed(int key, bool taken, bool& wasDown)
{
    const auto held = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    const bool down = !taken && held(key);
    const bool pressed = down && !wasDown;
    wasDown = down;
    if (!pressed || held(VK_CONTROL) || held(VK_MENU) || held(VK_LWIN) || held(VK_RWIN))
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId() || regpu::VrActive();
}

void CompareKeys()
{
    static const bool tTaken = KeyBound('T'), fTaken = KeyBound('F');
    static bool tDown = false, fDown = false;
    const auto tone = [](bool on) { std::thread([on] { Beep(on ? 1200 : 500, 120); }).detach(); }; // (Beep waits for its tone)
    if (ComparePressed('T', tTaken, tDown))
    {
        const int on = regpu::ToggleHdTextures();
        Log("T: HD textures %s", on < 0 ? "not there (no textures_hd.pak)" : on ? "on" : "off");
        if (on >= 0)
            tone(on != 0);
    }
    if (ComparePressed('F', fTaken, fDown))
    {
        const bool on = regpu::ToggleFxaa();
        Log("F: FXAA %s", on ? "on" : "off");
        tone(on);
    }
}

BOOL CALLBACK FindOurWindow(HWND w, LPARAM out)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    wchar_t cls[16] = {};
    if (pid == GetCurrentProcessId() && GetClassNameW(w, cls, 16) && wcscmp(cls, L"regpu") == 0 && !GetParent(w))
    {
        *reinterpret_cast<HWND*>(out) = w;
        return FALSE;
    }
    return TRUE;
}

void TitleLoop()
{
    SetThreadDescription(GetCurrentThread(), L"window title");
    HWND window = nullptr;
    uint64_t last = g_swaps.load();
    for (;;)
    {
        Sleep(1000);
        const uint64_t now = g_swaps.load();
        const uint64_t fps = now - last;
        last = now;
        if (!window || !IsWindow(window))
        {
            window = nullptr;
            EnumWindows(FindOurWindow, LPARAM(&window));
            if (!window)
                continue;
        }
        const std::wstring title = std::wstring(kTitle) + L" - " + std::to_wstring(fps) + L" FPS";
        SetWindowTextW(window, title.c_str());
    }
}
}

uint32_t VrRewriteShader(uint64_t hash, std::string& hlsl, bool pixel);

void GpuStart()
{
    const Settings& s = GetSettings();
    regpu::Config& c = regpu::GetConfig();
    c.width = s.width;
    c.height = s.height;
    c.aspectW = s.aspectW;
    c.aspectH = s.aspectH;
    c.fullscreen = s.fullscreen;
    c.vsync = s.vsync;
    c.maxFps = s.maxFps;
    c.enhance = s.enhance;
    c.msaa = s.msaa;
    c.fxaa = s.fxaa;
    c.lowPerformance = s.lowPerformance;
    // VR: ReGPU's layer reads these at Start.
    // (The final composite and the bloom chain's vertex shader: a screen filter on each eye, not a HUD element.)
    if (!getenv("REGPU_VR_SCREEN_VS"))
        _putenv_s("REGPU_VR_SCREEN_VS", "e0b5be1feb70ac93");
    if (s.lensMask && !getenv("REGPU_VR_LENS_MASK"))
        _putenv_s("REGPU_VR_LENS_MASK", "1");
    if (s.screenShake > 0 && !getenv("REGPU_VR_NO_SEAT_LOCK"))
        _putenv_s("REGPU_VR_NO_SEAT_LOCK", "1"); // asked for the shake: the in-car view keeps the game's motion too
    if (!getenv("REGPU_VR_CLEAR_VS"))
    {
        _putenv_s("REGPU_VR_CLEAR_VS", "9862cfa7a2bc20ec"); // the frame's clear, a drawn rectangle: a real clear in VR
        _putenv_s("REGPU_VR_CLEAR_PS", "8c8b535864c59f02");
    }
    if (!getenv("REGPU_VR_HUD_LAYER_VS"))
        _putenv_s("REGPU_VR_HUD_LAYER_VS", "21ea829726978ac8,3ed61a5355959e32,c8c72c62732db4c1"); // the panels' glass and their other 2D layers: no depth either
    if (!getenv("REGPU_VR_HUD_3D_VS"))
        _putenv_s("REGPU_VR_HUD_3D_VS", "d4f0a3c4018247c9,d0cb4228ca25ff92"); // of those below, the panels' 3D medals: they keep their depth
    if (!getenv("REGPU_VR_HUD_VS"))
        _putenv_s("REGPU_VR_HUD_VS", "380113a5f8092891,a6311cf11f1d88eb,da7f034395da2cd9,d4f0a3c4018247c9,d0cb4228ca25ff92"); // the HUD's and menus' 2D shaders, the panels' 3D medals
    if (s.vr && !getenv("REGPU_VR"))
        _putenv_s("REGPU_VR", "1");
    if (!s.vrEye.empty() && !getenv("REGPU_VR_EYE"))
        _putenv_s("REGPU_VR_EYE", s.vrEye.c_str());
    if (!getenv("REGPU_VR_HUD_CAR_DIST"))
        _putenv_s("REGPU_VR_HUD_CAR_DIST", std::to_string(s.hudDistance).c_str());
    if (!getenv("REGPU_VR_HUD_SCALE"))
        _putenv_s("REGPU_VR_HUD_SCALE", std::to_string(s.hudScale).c_str());
    if (s.vrScale != 100 && !getenv("REGPU_VR_SCALE"))
        _putenv_s("REGPU_VR_SCALE", std::to_string(s.vrScale).c_str());
    // The game's Present waits for the GPU to finish an earlier frame, and the GPU waited for each batch of
    // the frame to be recorded: recording and GPU work took turns (FX-8350 + GTX 970 race: GPU busy 13.5 ms
    // of a 27.8 ms frame). Submitting every 512 draws lets the GPU start early: 35.7 -> 43.9 fps there
    // (256: 44.2, 128: 43.1). Now always, not just in low performance mode; REGPU_SUBMIT_DRAWS=0 turns it off.
    if (!getenv("REGPU_SUBMIT_DRAWS"))
        _putenv("REGPU_SUBMIT_DRAWS=512");
    // ReGPU's copies of rewritten buffers made for FH1 (its shadow cascades' and skid marks' buffers,
    // rewritten in place) cost PGR4 16 fps on the FX race grid (45 -> 29.5) and fix nothing here: small
    // index buffers copied caught the strip-cut strips (drawn as expanded triangles again), full upload
    // hashes replaced the sampled ones, and a vertex buffer seen changing once stayed copied for good
    // (back in place after 120 quiet frames, as before). All three are live switches:
    // `regpuctl switch NAME 0` gives ReGPU's default.
    // REGPU_LEAN_FETCH (one sample per 2D pixel fetch, through a sampler table) is +1 fps there, the
    // race grid unchanged; REGPU_DRAW_THREAD is -7 fps on the FX, so it stays off.
    // REGPU_PLAIN_TEXTURES (a texture with nothing special in its fetch constant is only sampled) and REGPU_FINITE_MUL
    // (pixel shaders multiply plainly): 47.5 -> 55.4 fps together there at 1080p, where the GPU is the limit (=0: off).
    for (const char* name : { "REGPU_DIRECT_DYNAMIC_INDICES", "REGPU_UPLOAD_SAMPLED", "REGPU_DYNAMIC_EXPIRE", "REGPU_LEAN_FETCH",
                              "REGPU_PLAIN_TEXTURES", "REGPU_FINITE_MUL" })
        if (!getenv(name))
            _putenv_s(name, "1");
    // The title presents only on a vblank, and those come at twice the frame cap: with the cap at 60, a PC just short of
    // 60 fps was held at 40. Faster ones while it falls short (FX-8350 on four cores, 1080p main menu: 50.5 fps uncapped,
    // 40.0 capped without this, about 50 with it). 0: off.
    if (!getenv("REGPU_LATE_VBLANK_HZ"))
        _putenv_s("REGPU_LATE_VBLANK_HZ", "480");
    // The command processor is PGR4's limit (one thread, ~2600 draws a frame; the game's Present waits for
    // it). Early fences let the title's frame overlap the host GPU, and draw workers translate the long
    // segments between resolves (the race scene: ~1500 draws) on three more threads, in four pieces.
    // 5800X St Petersburg race at 720p and 1440p alike: start line 116 -> 158 fps, opening straight
    // 111 -> 137; paused frames pixel for pixel the same. Workers without early fences are slower (the
    // CPU and GPU still take turns), so they go together. Not on CPUs under 6 threads; the workers stay
    // off with an upscaler on (RendererParallelReady). `regpuctl switch REGPU_NO_DRAW_WORKERS 1`: serial.
    // AMD GPUs hung in races on 0.1.2-0.1.3 (DXGI_ERROR_DEVICE_HUNG in 85 of 96 AMD logs), from two command-list bugs
    // in the threading that NVIDIA tolerated (fixed in ReGPU; found with the D3D12 debug layer); 0.1.4 ran AMD without
    // these. settings.ini draw_workers / early_fences / async_splits = 1 or 0 override the default (on).
    auto on = [](int setting) { return setting != 0; };
    if (!getenv("REGPU_EARLY_FENCES") && on(s.earlyFences))
        _putenv_s("REGPU_EARLY_FENCES", "1");
    // Fences themselves land after the host GPU: told early, the title freed and overwrote scenery the GPU had yet to draw
    // (exploded geometry; REGPU_TRACE_OVERWRITE counted 24 overwrites in a race-restart test, 0 this way). Its Present no
    // longer waits on them (hooks/present_wait.cpp), which keeps the frame overlapping the GPU.
    if (!getenv("REGPU_TRUTHFUL_FENCES") && !getenv("PGR4_LYING_FENCES") && on(s.earlyFences))
        _putenv_s("REGPU_TRUTHFUL_FENCES", "1");
    // Interrupts and scratch write-backs need not wait for fences still behind the host GPU: draining them on the
    // command processor made it and the GPU take turns (London grid 86 -> 147 fps, RTX 4070, and 0 overwrites in the
    // race-restart test). Fences themselves still land after the GPU. PGR4_FENCE_ORDER=1: the drain, as in 0.1.7.
    if (getenv("REGPU_TRUTHFUL_FENCES") && !getenv("REGPU_NO_FENCE_ORDER") && !getenv("PGR4_FENCE_ORDER"))
        _putenv_s("REGPU_NO_FENCE_ORDER", "1");
    if (!getenv("REGPU_DRAW_WORKERS") && on(s.drawWorkers) && std::thread::hardware_concurrency() >= 6)
        _putenv_s("REGPU_DRAW_WORKERS", "3");
    // async_splits=0 covers the splits at fences too (handed to the replay thread since 0.3.0).
    if (!on(s.asyncSplits))
    {
        if (!getenv("REGPU_SYNC_SPLITS"))
            _putenv_s("REGPU_SYNC_SPLITS", "1");
        if (!getenv("REGPU_SYNC_FENCE_SPLITS"))
            _putenv_s("REGPU_SYNC_FENCE_SPLITS", "1");
    }
    // The launcher's "Hide the shader compiler box" (the first-boot screen stays).
    if (s.hideShaderOverlay && !getenv("REGPU_NO_OVERLAY"))
        _putenv_s("REGPU_NO_OVERLAY", "1");
    // FSR 1 is off for now (0.1.2): with it on, the menus drew their panels twice at two scales. FSR 4 is
    // to replace it. PGR4_UPSCALER still turns it on, for work on it.
    c.upscaler = getenv("PGR4_UPSCALER") ? regpu::Config::Upscaler(uint32_t(s.upscaler)) : regpu::Config::Upscaler(0);
    c.quality = s.quality;
    c.sharpness = s.sharpness;
    c.userDir = UserDir();
    // Sharper textures (the pack made for PGR4 2026, a download of its own): beside pgr4.exe, else in the user folder.
    c.hdTextures = s.hdTextures;
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    for (const std::filesystem::path& folder : { std::filesystem::path(exe).parent_path(), std::filesystem::path(UserDir()) })
        if (std::error_code ec; c.hdPack.empty() && std::filesystem::exists(folder / "textures_hd.pak", ec))
            c.hdPack = folder / "textures_hd.pak";
    c.windowTitle = kTitle;
    // About 5,000 draws a frame in menus: 64 MB overflowed and dropped the scene's full-screen copy.
    c.uploadRingMB = 256;

    regpu::Host& h = regpu::GetHost();
    h.base = g_base;
    h.physicalSection = PhysicalSection();
    h.alloc = [](bool physical, uint32_t size, uint32_t align) { return GuestAlloc(physical ? Heap::Physical : Heap::Virtual, size, align); };
    h.createThread = [](const char* name, void (*body)(PPCContext&)) { CreateHostGuestThread(name, body); };
    h.currentPcr = [] { return CurrentGuestThread()->pcr; };
    h.guestCall = [](PPCContext& ctx, uint32_t address) { GuestCall(ctx, address); };
    h.interruptLockAcquire = [](int cpu) { InterruptLockAcquire(cpu); };
    h.interruptLockRelease = [] { InterruptLockRelease(); };
    h.cpuUsage = [](double wallSeconds) { return GuestThreadCpuUsage(wallSeconds); };
    h.logThreadStacks = [](const char* why) { LogAllHostThreadStacks(why); };
    h.currentStack = [](int maxFrames) { return CurrentHostStack(maxFrames); };
    h.slowFrame = [](double ms) { SpikeDump(ms); };
    h.onSwap = [](uint64_t) {
        g_swaps.fetch_add(1, std::memory_order_relaxed);
        // F8: recentre the seat on the head. Asked of the keyboard, not the window: in a headset the game's window often hasn't the focus.
        static bool f8Down = false;
        const bool f8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (f8 && !f8Down && regpu::VrActive())
        {
            regpu::VrRecentre();
            Log("vr: F8: recentre");
        }
        f8Down = f8;
        CompareKeys();
    };
    std::thread(TitleLoop).detach();
    // The first boot: every shader in the executable, then the shipped pipeline list, behind PGR4's own screen.
    h.staticShaders = StaticShaders;
    h.staticShadersSaved = StaticShadersSaved;
    h.bootScreen = BootScreenCompose;
    h.rewriteShader = VrRewriteShader; // hooks/vr.cpp
    h.pipelineSeed = [] { return kPipelineSeed; };
    // Wide outputs: the menus' text (the two pixel shaders reading the font atlas) runs off the 16:9 screen
    // ("XBOX LIVE MARKETPLACE" on the main menu): squeezed whole, not stretched across the margin. The other
    // 2D draws keep their vertices past the edges there (the pre-race frame's bars reach past the screen).
    h.wideSqueezeEdges = [](uint64_t, uint64_t ps) { return ps == 0x7844a177980e12c7ull || ps == 0x21e0182ccb9bc6ecull; };
    if (getenv("PGR4_BOOTSCREEN_PREVIEW"))
        BootScreenPreview();
    regpu::Start();
    if (s.anisotropy >= 0)
        regpu::SetAnisotropy(s.anisotropy);
}
