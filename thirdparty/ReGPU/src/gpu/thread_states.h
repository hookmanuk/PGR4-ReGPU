#pragma once
// REGPU_THREAD_STATES=1 (with REGPU_PERF): a sampler of every thread of this process (NtQuerySystemInformation, about every
// 0.3 ms): ready (off its core, waiting for one), running, or waiting and on what. ThreadStatesDump logs the last `ms` of
// one thread's samples after a stall, so a D3D12 call that took 2.5 ms says whether the thread was preempted or blocked.
// (The whole-system query takes 2-4 ms itself, so it rarely catches a 2.5 ms stall: use REGPU_STALL_STACKS.)
//
// REGPU_STALL_STACKS=1 (with REGPU_PERF): a watchdog that, when a D3D12 call bracketed by StallWatchBegin/End has run for
// over 1.2 ms, suspends that thread, walks its stack (dbghelp, export names: ntdll waits, win32u kernel calls, the driver's
// module and offset) and resumes it, logging "stall stack: ...". Says what the driver was blocked on.
#include <windows.h>

void ThreadStatesStart();
void ThreadStatesDump(DWORD threadId, double ms);

void StallWatchBegin(const char* what);
void StallWatchEnd();
// After a stall of `ms` on processor `cpu` (REGPU_STALL_STACKS): where that core's time went.
void CpuAccountDump(unsigned cpu, double ms);
