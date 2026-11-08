#include "gpu/thread_states.h"

#include <winternl.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "log.h"

namespace
{
// winternl.h leaves out the thread array; this is the documented layout.
struct ThreadInfo
{
    LARGE_INTEGER KernelTime, UserTime, CreateTime;
    ULONG WaitTime;
    PVOID StartAddress;
    CLIENT_ID ClientId;
    LONG Priority, BasePriority;
    ULONG ContextSwitches, ThreadState, WaitReason;
};
struct ProcessInfo
{
    ULONG NextEntryOffset, NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount, NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime, UserTime, KernelTime;
    UNICODE_STRING ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
    ULONG HandleCount, SessionId;
    ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize, VirtualSize;
    ULONG PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage, QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage,
        PrivatePageCount;
    LARGE_INTEGER ReadOperationCount, WriteOperationCount, OtherOperationCount, ReadTransferCount, WriteTransferCount, OtherTransferCount;
    ThreadInfo Threads[1];
};
typedef NTSTATUS(NTAPI* QuerySystemInformation)(SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);

struct Sample
{
    double t; // ms, QPC
    uint8_t state, reason;
    uint32_t switches;
};
std::mutex g_mutex;
std::map<DWORD, std::deque<Sample>> g_rings;
std::atomic<bool> g_on{ false }, g_started{ false };

int64_t Qpc()
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}
int64_t QpcFrequency()
{
    static const int64_t f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x.QuadPart; }();
    return f;
}
double NowMs() { return double(Qpc()) * 1000.0 / double(QpcFrequency()); }

// About 0.3 ms without a timer: yield until the clock passes.
void ShortPause()
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(300);
    while (std::chrono::steady_clock::now() < until)
        SwitchToThread();
}

const char* StateName(unsigned s)
{
    static const char* names[] = { "initialized", "READY", "running", "standby", "terminated", "waiting", "transition", "deferred-ready" };
    return s < 8 ? names[s] : "?";
}

const char* ReasonName(unsigned r)
{
    switch (r)
    {
    case 0: return "Executive";
    case 1: return "FreePage";
    case 2: return "PageIn";
    case 5: return "Suspended";
    case 6: return "UserRequest";
    case 7: return "WrExecutive";
    case 8: return "WrFreePage";
    case 9: return "WrPageIn";
    case 13: return "WrUserRequest";
    case 15: return "WrQueue";
    case 16: return "WrLpcReceive";
    case 17: return "WrLpcReply";
    case 18: return "WrVirtualMemory";
    case 19: return "WrPageOut";
    case 20: return "WrRendezvous";
    case 21: return "WrKeyedEvent";
    case 22: return "WrTerminated";
    case 23: return "WrProcessInSwap";
    case 24: return "WrCpuRateControl";
    case 25: return "WrCalloutStack";
    case 26: return "WrKernel";
    case 27: return "WrResource";
    case 28: return "WrPushLock";
    case 29: return "WrMutex";
    case 30: return "WrQuantumEnd";
    case 31: return "WrDispatchInt";
    case 32: return "WrPreempted";
    case 33: return "WrYieldExecution";
    case 34: return "WrFastMutex";
    case 35: return "WrGuardedMutex";
    case 36: return "WrRundown";
    case 37: return "WrAlertByThreadId";
    case 38: return "WrDeferredPreempt";
    default: return "?";
    }
}

void Run()
{
    SetThreadDescription(GetCurrentThread(), L"thread states");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); // (it must get a core to see the others)
    auto query = reinterpret_cast<QuerySystemInformation>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    if (!query)
        return;
    const HANDLE self = reinterpret_cast<HANDLE>(uintptr_t(GetCurrentProcessId()));
    std::vector<uint8_t> buffer(1 << 20);
    for (;;)
    {
        ShortPause();
        ULONG needed = 0;
        NTSTATUS st = query(SystemProcessInformation, buffer.data(), ULONG(buffer.size()), &needed);
        if (ULONG(0xC0000004) == ULONG(st)) // STATUS_INFO_LENGTH_MISMATCH
        {
            buffer.resize(size_t(needed) + (256 << 10));
            continue;
        }
        if (st != 0)
            continue;
        const double t = NowMs();
        for (const uint8_t* p = buffer.data();;)
        {
            const ProcessInfo* pi = reinterpret_cast<const ProcessInfo*>(p);
            if (pi->UniqueProcessId == self)
            {
                std::lock_guard lock(g_mutex);
                for (ULONG i = 0; i < pi->NumberOfThreads; i++)
                {
                    const ThreadInfo& ti = pi->Threads[i];
                    auto& ring = g_rings[DWORD(uintptr_t(ti.ClientId.UniqueThread))];
                    ring.push_back({ t, uint8_t(ti.ThreadState), uint8_t(ti.WaitReason), ti.ContextSwitches });
                    if (ring.size() > 64)
                        ring.pop_front();
                }
                break;
            }
            if (!pi->NextEntryOffset)
                break;
            p += pi->NextEntryOffset;
        }
    }
}

// --- stall stacks ---------------------------------------------------------------------------------------------------
struct Watched
{
    HANDLE thread = nullptr;
    DWORD id = 0;
    std::atomic<int64_t> since{ 0 }; // QPC when the current call began, 0 outside a call
    std::atomic<const char*> what{ nullptr };
    std::atomic<bool> captured{ false };
};
constexpr int kMaxWatched = 64;
Watched g_watched[kMaxWatched];

// Per-processor time accounting (SystemProcessorPerformanceInformation, no admin needed): sampled by the watchdog, so a
// stall can say where its core's time went: idle, another thread in user or kernel mode, DPCs or interrupts.
struct CpuTimes
{
    LARGE_INTEGER IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
};
struct CpuSample
{
    int64_t qpc;
    std::vector<CpuTimes> cpus;
};
std::mutex g_cpuMutex;
std::deque<CpuSample> g_cpuRing; // the last ~40 samples (12 ms)
void SampleCpus(QuerySystemInformation query, int cpuCount)
{
    CpuSample sample;
    sample.cpus.resize(cpuCount);
    ULONG got = 0;
    if (query(SystemProcessorPerformanceInformation, sample.cpus.data(), ULONG(sizeof(CpuTimes) * cpuCount), &got) != 0)
        return;
    sample.qpc = Qpc();
    std::lock_guard lock(g_cpuMutex);
    g_cpuRing.push_back(std::move(sample));
    if (g_cpuRing.size() > 40)
        g_cpuRing.pop_front();
}
std::atomic<int> g_watchedCount{ 0 };
std::atomic<bool> g_stallWatch{ false };
thread_local Watched* t_watched = nullptr;

Watched* RegisterWatched()
{
    const int i = g_watchedCount.fetch_add(1);
    if (i >= kMaxWatched)
        return nullptr;
    Watched& w = g_watched[i];
    w.id = GetCurrentThreadId();
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &w.thread, THREAD_ALL_ACCESS, FALSE, 0);
    return &w;
}

std::string FrameName(DWORD64 addr)
{
    char buf[256];
    IMAGEHLP_MODULE64 mi{};
    mi.SizeOfStruct = sizeof(mi);
    const char* module = SymGetModuleInfo64(GetCurrentProcess(), addr, &mi) ? mi.ModuleName : "?";
    alignas(SYMBOL_INFO) char symbolBuffer[sizeof(SYMBOL_INFO) + 256] = {};
    SYMBOL_INFO* sym = reinterpret_cast<SYMBOL_INFO*>(symbolBuffer);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), addr, &disp, sym))
        snprintf(buf, sizeof(buf), " %s!%s+0x%llx", module, sym->Name, (unsigned long long)disp);
    else
        snprintf(buf, sizeof(buf), " %s+0x%llx", module, (unsigned long long)(addr - mi.BaseOfImage));
    return buf;
}

void WatchRun()
{
    SetThreadDescription(GetCurrentThread(), L"stall stacks");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    const int64_t limit = QpcFrequency() * 12 / 10000; // 1.2 ms
    int logged = 0;
    auto query = reinterpret_cast<QuerySystemInformation>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const int cpuCount = int(si.dwNumberOfProcessors);
    for (;;)
    {
        ShortPause();
        if (query)
            SampleCpus(query, cpuCount);
        const int n = std::min(g_watchedCount.load(), kMaxWatched);
        const int64_t now = Qpc();
        for (int i = 0; i < n; i++)
        {
            Watched& w = g_watched[i];
            const int64_t since = w.since.load();
            if (!since || !w.thread || w.captured.load() || now - since < limit)
                continue;
            w.captured.store(true);
            if (SuspendThread(w.thread) == DWORD(-1))
                continue;
            std::string line;
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(w.thread, &ctx))
            {
                SymRefreshModuleList(GetCurrentProcess()); // (modules loaded since SymInitialize: the driver)
                STACKFRAME64 sf{};
                sf.AddrPC.Offset = ctx.Rip;
                sf.AddrPC.Mode = AddrModeFlat;
                sf.AddrFrame.Offset = ctx.Rbp;
                sf.AddrFrame.Mode = AddrModeFlat;
                sf.AddrStack.Offset = ctx.Rsp;
                sf.AddrStack.Mode = AddrModeFlat;
                for (int depth = 0; depth < 14; depth++)
                {
                    if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), w.thread, &sf, &ctx, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) || !sf.AddrPC.Offset)
                        break;
                    line += FrameName(sf.AddrPC.Offset);
                }
            }
            ResumeThread(w.thread);
            const bool still = w.since.load() == since;
            if (logged++ < 200)
                Log("stall stack: thread %u, %s for %.1f ms%s:%s", w.id, w.what.load() ? w.what.load() : "?", double(now - since) * 1000.0 / double(QpcFrequency()),
                    still ? "" : " (it finished as the stack was taken)", line.c_str());
        }
    }
}
} // namespace

void ThreadStatesStart()
{
    if (g_started.exchange(true))
        return;
    if (getenv("REGPU_THREAD_STATES"))
    {
        g_on.store(true);
        std::thread(Run).detach();
        Log("thread states: sampling every thread's state about every 0.3 ms (REGPU_THREAD_STATES)");
    }
    if (getenv("REGPU_STALL_STACKS"))
    {
        g_stallWatch.store(true);
        std::thread(WatchRun).detach();
        Log("stall stacks: a watchdog takes the stack of a D3D12 call that has run over 1.2 ms (REGPU_STALL_STACKS)");
    }
}

void ThreadStatesDump(DWORD threadId, double ms)
{
    if (!g_on.load())
        return;
    std::vector<Sample> s;
    {
        std::lock_guard lock(g_mutex);
        auto it = g_rings.find(threadId);
        if (it == g_rings.end())
            return;
        s.assign(it->second.begin(), it->second.end());
    }
    const double now = NowMs();
    std::string line;
    char buf[96];
    int running = 0, ready = 0, waiting = 0;
    for (const Sample& x : s)
    {
        if (now - x.t > ms)
            continue;
        (x.state == 2 ? running : x.state == 1 || x.state == 7 || x.state == 3 ? ready : waiting)++;
        snprintf(buf, sizeof(buf), " -%.1f:%s%s%s", now - x.t, StateName(x.state), x.state == 5 ? "/" : "", x.state == 5 ? ReasonName(x.reason) : "");
        line += buf;
    }
    Log("thread states: thread %u in the last %.0f ms: running %d, ready %d, waiting %d samples (switches %u):%s", threadId, ms, running, ready, waiting, s.empty() ? 0u : s.back().switches, line.c_str());
}

void CpuAccountDump(unsigned cpu, double ms)
{
    if (!g_stallWatch.load())
        return;
    CpuSample before, after;
    {
        std::lock_guard lock(g_cpuMutex);
        if (g_cpuRing.size() < 2)
            return;
        after = g_cpuRing.back();
        const int64_t want = after.qpc - int64_t(ms * double(QpcFrequency()) / 1000.0);
        before = g_cpuRing.front();
        for (const CpuSample& x : g_cpuRing)
            if (x.qpc <= want)
                before = x;
    }
    if (cpu >= after.cpus.size() || cpu >= before.cpus.size())
        return;
    const CpuTimes& a = before.cpus[cpu];
    const CpuTimes& b = after.cpus[cpu];
    auto d = [](const LARGE_INTEGER& x, const LARGE_INTEGER& y) { return double(y.QuadPart - x.QuadPart) / 10000.0; }; // 100 ns -> ms
    const double idle = d(a.IdleTime, b.IdleTime), kernel = d(a.KernelTime, b.KernelTime), user = d(a.UserTime, b.UserTime), dpc = d(a.DpcTime, b.DpcTime), irq = d(a.InterruptTime, b.InterruptTime);
    Log("stall core: cpu %u over the last %.1f ms (samples %.1f ms apart): idle %.1f, kernel %.1f (of it dpc %.1f, interrupt %.1f), user %.1f ms, interrupts %lu",
        cpu, ms, double(after.qpc - before.qpc) * 1000.0 / double(QpcFrequency()), idle, kernel - idle, dpc, irq, user, (unsigned long)(b.InterruptCount - a.InterruptCount));
}

void StallWatchBegin(const char* what)
{
    if (!g_stallWatch.load())
        return;
    if (!t_watched)
        t_watched = RegisterWatched();
    if (!t_watched)
        return;
    t_watched->what.store(what);
    t_watched->captured.store(false);
    t_watched->since.store(Qpc());
}

void StallWatchEnd()
{
    if (t_watched)
        t_watched->since.store(0);
}
