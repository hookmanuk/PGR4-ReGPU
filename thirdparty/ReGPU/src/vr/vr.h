#pragma once
// VR: an OpenXR session on ReGPU's D3D12 device. One pass draws both eyes into 2-layer EDRAM surfaces
// (renderer.cpp: each draw twice, the vertex shader picking the layer and the eye's matrix). The game keeps
// drawing its own view; the eye's view comes in as a transform of its clip space, so its shaders need nothing.
// REGPU_VR=1 turns it on. REGPU_VR_EYE=WxH overrides the runtime's recommended eye size.
#include <vector>
#include <cstdint>

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Fence;
struct ID3D12Resource;

namespace vr
{
bool Enabled();
// Before the D3D12 device: the instance and system. Sets Config's output size to the eye size and its user
// folder to <userDir>/vr (the VR shaders are their own build). False (flat) when no runtime answers.
bool Preinit();
// The adapter the runtime wants the device on (false: any). `luid` is a LUID*.
bool AdapterLuid(void* luid);
// After the device: the session, spaces and swapchains.
void Start(ID3D12Device* device, ID3D12CommandQueue* queue);

uint32_t EyeWidth();
uint32_t EyeHeight();

// An eye's view for the frame being drawn, seen from the seat, in the view's axes (x right, y up, -z ahead),
// in metres, relative to the recentred head.
struct Eye
{
    float rotation[9]; // eye to seat, rows
    float position[3]; // the eye in the seat's axes
    float tanLeft, tanRight, tanUp, tanDown;
};
struct Views
{
    Eye eye[2];
    uint64_t serial = 0; // changes when the views do
};
const Views& CurrentViews();
// The headset's hidden area, per eye: a triangle list, x y as view tangents. Empty if the runtime gives none.
const std::vector<float>& HiddenMesh(int eye);
// The head (the eyes' mean orientation) relative to the seat, rows, x right, y up, z behind. False before the first located frame.
bool HeadRotation(float rows[9]);
// The eye as seen from a camera the game has already turned by `turned` (rows, same axes).
Eye TurnedEye(const Eye& eye, const float turned[9]);

// The game's projection in D3D clip space: x = sx vx + cx vz, y = sy vy + cy vz, z = a vz + b, w = k vz.
struct Projection
{
    float sx, sy, cx, cy, a, b, k;
};
// From a view-projection matrix (rows, as clip.i = dot(row i, position)). False when it isn't a perspective
// camera with an orthonormal view.
bool ProjectionFromViewProjection(const float rows[4][4], Projection& out);
// The matrix (rows) that takes the game's final clip position to this eye's. worldScale: game units a metre.
// `seat`, if given: a rigid move of the view first (3 rows of 4, in the seat's axes: x right, y up, z = -forward).
void EyeMatrix(const Eye& eye, const Projection& p, float worldScale, float out[4][4], const float* seat = nullptr);
// The HUD's box: flat clip positions (x, y in -1..1, w = 1) to a plane fixed in front of the seat.
// inCar: at the size and distance asked for (REGPU_VR_HUD_SCALE, percent; REGPU_VR_HUD_CAR_DIST, cm); menus keep theirs.
void HudMatrix(const Eye& eye, float out[4][4], bool inCar);
// A picture an eye saw (`was`), whole, put back where that eye saw it: flat clip positions to `eye`'s, by direction only.
void FrozenViewMatrix(const Eye& eye, const Eye& was, float out[4][4]);

// The headset's frames run on their own thread and queue, as in the Uncharted and Burnout VR: xrWaitFrame, the head, a token for
// the game; then it waits for the GPU to finish a new game frame, and only then xrBeginFrame, copies it and xrEndFrame with the pose it
// was drawn with. A slow frame makes the headset's frame late, and the runtime sees it. The renderer only publishes:
// SnapshotViews at a frame's start (the views its draws use); at its end BeginPublish gets images, in COPY_SOURCE state, which it copies the eyes into
// in the frame's last command list; Publish, once that list and the fence are on the queue, hands them over.
struct EyeTargets
{
    ID3D12Resource* image[2] = { nullptr, nullptr };
};
void SnapshotViews();
bool BeginPublish(ID3D12Resource* like, EyeTargets& out);
void Publish(ID3D12Fence* frameFence, uint64_t frameValue);
// The game's swap: one game frame per headset frame (the game's own thread, in VdSwap).
void PaceGameSwap();
// Recentre the seat on the head at the next located frame.
void Recentre();
// Frames submitted, and the runtime's display period (0 until known), for the log.
uint64_t SubmittedFrames();
double DisplayPeriodSeconds();
} // namespace vr
