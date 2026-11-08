#pragma once
// The renderer's frame-critical threads (command processor, draw workers, command list replay, VR frames): their
// scheduling priority and placement, for experiments on the frame's spikes (4D5307F9-notes, 2026-11-08).
//
// REGPU_PRIORITY=normal|above|highest (default normal: above normal changed nothing on the grid's 2.5 ms stalls, which
// are machine-wide freezes), REGPU_PRIORITY_CLASS=normal|above (the whole process one step above other processes).
// REGPU_CPU_CP / REGPU_CPU_WORKERS=a,b,c / REGPU_CPU_REPLAY / REGPU_CPU_VR: a logical processor per thread, its ideal one,
// or its only one with REGPU_PIN=1.
void RenderThreadPriority(const char* role);
