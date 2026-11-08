#include "gpu/thread_priority.h"

#include <windows.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>

#include "log.h"

namespace
{
std::atomic<bool> g_classDone{ false };
std::atomic<int> g_workerIndex{ 0 };

const char* Setting(const char* name, const char* fallback)
{
    const char* v = getenv(name);
    return v && *v ? v : fallback;
}

// The n-th number of a comma list, or -1.
int Nth(const char* list, int n)
{
    if (!list)
        return -1;
    const char* p = list;
    for (int i = 0; i < n; i++)
    {
        p = strchr(p, ',');
        if (!p)
            return -1;
        p++;
    }
    return atoi(p);
}

// REGPU_CPU_CP, REGPU_CPU_WORKERS (comma list, one per draw worker), REGPU_CPU_REPLAY, REGPU_CPU_VR: a logical processor
// for the thread: its ideal processor, or with REGPU_PIN=1 its only one (SetThreadAffinityMask). For placing the frame's
// threads on separate physical cores, or for forcing two onto SMT siblings to see what that costs.
void Place(const char* role)
{
    // Default (unless REGPU_CPU_NONE): each on its own physical core, the first logical processor of cores 1-6, so none of
    // them is given a sibling of another's as its ideal processor for a whole boot (the "slow boot": the command processor
    // 20-25% slower all boot, 1% low ~55; forced on cpu 0 beside a worker on cpu 1 it lost 5 FPS of 1% low).
    const bool none = getenv("REGPU_CPU_NONE") != nullptr;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const int logical = int(si.dwNumberOfProcessors);
    auto fallback = [&](int cpu) { return none || logical < 14 ? -1 : cpu; };
    int cpu = -1;
    if (strcmp(role, "command processor") == 0)
        cpu = getenv("REGPU_CPU_CP") ? Nth(getenv("REGPU_CPU_CP"), 0) : fallback(2);
    else if (strcmp(role, "draw worker") == 0)
    {
        const int i = g_workerIndex.fetch_add(1);
        cpu = getenv("REGPU_CPU_WORKERS") ? Nth(getenv("REGPU_CPU_WORKERS"), i) : fallback(i < 3 ? 4 + 2 * i : -1);
    }
    else if (strcmp(role, "command list replay") == 0)
        cpu = getenv("REGPU_CPU_REPLAY") ? Nth(getenv("REGPU_CPU_REPLAY"), 0) : fallback(10);
    else if (strcmp(role, "vr frames") == 0)
        cpu = getenv("REGPU_CPU_VR") ? Nth(getenv("REGPU_CPU_VR"), 0) : fallback(12);
    if (cpu < 0 || cpu >= logical)
        return;
    const bool pin = getenv("REGPU_PIN") != nullptr;
    bool ok;
    if (pin)
        ok = SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << cpu) != 0;
    else
        ok = SetThreadIdealProcessor(GetCurrentThread(), DWORD(cpu)) != DWORD(-1);
    Log("priority: %s thread %lu %s cpu %d%s", role, GetCurrentThreadId(), pin ? "pinned to" : "ideal", cpu, ok ? "" : " (failed)");
}
} // namespace

void RenderThreadPriority(const char* role)
{
    if (!g_classDone.exchange(true))
    {
        const char* c = Setting("REGPU_PRIORITY_CLASS", "normal");
        if (strcmp(c, "above") == 0)
            Log("priority: process class %s (REGPU_PRIORITY_CLASS)", SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS) ? "above normal" : "unchanged (SetPriorityClass failed)");
    }
    const char* p = Setting("REGPU_PRIORITY", "normal");
    int level = THREAD_PRIORITY_NORMAL;
    if (strcmp(p, "above") == 0)
        level = THREAD_PRIORITY_ABOVE_NORMAL;
    else if (strcmp(p, "highest") == 0)
        level = THREAD_PRIORITY_HIGHEST;
    else if (strcmp(p, "normal") != 0)
        Log("priority: REGPU_PRIORITY=%s is not normal, above or highest: normal", p);
    if (level != THREAD_PRIORITY_NORMAL && !SetThreadPriority(GetCurrentThread(), level))
        Log("priority: %s: SetThreadPriority(%d) failed (%lu)", role, level, GetLastError());
    static std::atomic<int> logged{ 0 };
    if (logged++ < 8)
        Log("priority: %s thread %lu at %s (REGPU_PRIORITY)", role, GetCurrentThreadId(), level == THREAD_PRIORITY_NORMAL ? "normal" : level == THREAD_PRIORITY_ABOVE_NORMAL ? "above normal" : "highest");
    Place(role);
}
