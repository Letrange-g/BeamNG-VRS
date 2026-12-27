#pragma once
#include "triple_view.hpp"
#include <cstdint>

// M8.54 triple view, Direct3D 12 side (see triple_view.hpp). Runs on the game's
// OpenXR queue, after the game's own work for the frame:
//  - captureEye copies each sharp eye image just before the game releases it
//    (afterwards the runtime owns it);
//  - compose draws each full-field-of-view output image from the middle view
//    and the copied sharp window, into this layer's own swapchain images.
namespace beamng_triple_d3d12 {
using LogFn = void (*)(const char*);
// Compiles the shader and creates the device objects. False: triple view stays off.
bool init(void* device, void* queue, LogFn log);
bool ready();
// texture: the game's eye image (ID3D12Resource*, RENDER_TARGET state), eye 0 = left.
// key: the swapchain it belongs to (frame generation layers submit images of their own).
void captureEye(uint64_t texture, int eye, uint64_t key);
// M8.59: fixes which released image each eye's submitted swapchain shows. Call first thing in
// xrEndFrame: a layer above may release the next frame's image from another thread while
// this frame is still being composed.
void pinEyes(const uint64_t keys[2]);
// M8.59: keeps a copy of each wide view when a new picture of it was submitted, so one drawn
// every other frame (or a target the game has reused since) still shows a whole picture.
// serial: per eye, the pose serial of the kept picture (0 = unknown). Call before compose.
void keepWide(uint64_t serial[2]);
// Test aid: writes the next composed pair's inputs to `folder` (raw pixels and a text file).
void dumpNext(const wchar_t* folder);
struct EyeInput {
 beamng_triple::Constants constants{}; // out, win, middle (half extents, feather), rotation rows
 int32_t rectX = 0, rectY = 0, rectWidth = 0, rectHeight = 0; // sharp window in the game's image
};
// outputs: this layer's swapchain images (ID3D12Resource*, RENDER_TARGET state).
// middle: compose the wide views (false: black around the sharp window).
// Each eye uses its own wide view (M8.55).
bool compose(const EyeInput eyes[2], const uint64_t outputs[2], bool middle);
}
