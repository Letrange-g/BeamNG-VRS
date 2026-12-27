#pragma once
#include "ffr_pattern.hpp"
#include "scissor_crop.hpp"
#include <cstddef>
#include <cstdint>

// M8.41/M8.42: Direct3D 12 side of BeamNG-VRS. BeamNG 0.40 hands its D3D12
// device and queue to the OpenXR layer in xrCreateSession. From there this
// module hooks render-target binding to:
//  - M8.41 (diagnostics runs only): report VRS support and the render-target
//    sizes bound per frame;
//  - M8.42: apply a tile-based shading-rate image (VRS Tier 2) to eye-shaped
//    render targets, at the game's internal render size and at full size.
//  - M8.43: the [Scissor], [LensMask] and [Debug] options. Eye-shaped targets
//    get their scissor rectangles clipped to the crop; the lens corners get
//    the coarsest rate; and before each OpenXR eye image is released, its
//    cropped edges and lens corners are cleared to black and the debug
//    outline is drawn on it.
// Both eyes share the same intermediate targets, so each tile uses the finer
// rate of the two eyes (the M8.32 combined pattern), and the render-time crop
// keeps what either eye needs. Implemented in d3d12_probe.cpp with the C COM
// interface.
namespace beamng_d3d12 {
using LogFn = void (*)(const char*);
struct Foveation {
 bool enabled = false;
 bool gaze = false;          // Follow eye tracking; otherwise fixed center.
 float center = .25f, middle = .55f;
 uint8_t middleRate = beamng_ffr::rate(2, 2), outerRate = beamng_ffr::rate(4, 4);
 beamng_ffr::Shape shape = beamng_ffr::Shape::Circle;
 uint32_t graceMs = 30;
};
struct Effects {
 bool crop = false;
 beamng_scissor::Margins margins[2]{}; // Left eye, right eye.
 bool lensMask = false;
 double lensSize = 1.15;
 bool outline = false;                  // Drawn only while foveation is active.
 // M8.44: the OpenXR layer already removed the margins from the field of view,
 // so eye images are the kept part only; crop is then off and margins place the
 // lens ellipse, which stays relative to the full eye image.
 bool fovCrop = false;
 // M8.55 quad views: size of the left wide view's render targets to follow (0 = off);
 // the right one's is two rows taller.
 // Not an eye-image effect, so any() leaves it out.
 uint32_t middleWidth = 0, middleHeight = 0;
 bool any() const { return crop || lensMask || outline; }
};
// Installs the hooks once per process and selects this device for VRS and
// the effects. With nothing requested it changes nothing. Returns false
// (rendering untouched) when the device or a hook cannot be used.
bool attach(void* device, void* queue, LogFn log, bool diagnostics, const Foveation& foveation,
            const Effects& effects = {});
// Called just before xrReleaseSwapchainImage for an eye image (ID3D12Resource*,
// in RENDER_TARGET state; eye 0 = left). The game's rendering to it has been
// submitted on the OpenXR queue, so work submitted here runs after it.
void finishEyeImage(uint64_t texture, int eye, uint32_t dxgiFormat);
// Known OpenXR eye swapchain textures (ID3D12Resource*), marked in reports.
void setEyeImages(const uint64_t* images, size_t count);
// OpenXR eye swapchain size; render targets with the same aspect ratio at
// 12.5-100% of this size receive the shading-rate image.
void setEyeSize(uint32_t width, uint32_t height);
// Projected gaze per eye in [0,1] image coordinates; bit i of mask = eye i valid.
void setGaze(const float u[2], const float v[2], uint32_t mask);
// M8.52: called once per xrWaitFrame with the time the game spent blocked in it and the
// headset's display period (both ms; period 0 = unknown). Feeds the M8.47 verdict.
void frameWaited(double waitMs, double periodMs);
// Called once per xrEndFrame: updates shading-rate images, logs diagnostics.
void frame();
// M8.55: wide view `view`'s (0 = left eye, 1 = right) latest color target
// (ID3D12Resource*), its render-target format and its last recorded resource state.
// False until the game has drawn into a target of that view's size (middleWidth x
// middleHeight for the left, two rows taller for the right).
// M8.59 serial: the pose serial (setPoseSerial) of the newest drawing of it that was submitted
// to the queue; 0 = not known. It says which eye poses the picture in it belongs to.
struct MiddleTarget { uint64_t resource = 0; uint32_t format = 0, state = 0; uint64_t bindFrame = 0, serial = 0; };
// M8.59: number of the xrLocateViews call whose poses the game renders with from now on.
void setPoseSerial(uint64_t serial);
// M8.59: smoothed GPU time of the game's own work per frame (ms); 0 = not measured.
double gameGpuMs();
bool middleTarget(int view, MiddleTarget& out);
// The number of frame() calls so far, to tell a current middle target from a stale one.
uint64_t frameCount();
// Submits one of this DLL's own command lists (counted as "mod" GPU time).
void executeOwn(void* queue, void* list);
}
