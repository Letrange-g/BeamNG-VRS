# Configuration

The release ZIP puts `BeamNG-VRS.ini` beside `Launch-BeamNG-VRS.cmd` at the extraction root. Edit it in Notepad and restart BeamNG. The launcher validates it before starting the game. No INI editor application is required. When upgrading from beta.7 or earlier, restore your saved INI here; the old nested copy is not used by the new launcher.

| Section | Setting | Default | Meaning |
| --- | --- | --- | --- |
| Foveation | `Enabled` | `true` | Apply VRS. Set `false` for scissor-only or turbo-only use; those settings remain independent. Beta.10+. |
| Foveation | `AllPasses` | `true` | Also apply VRS to the game's internal eye-sized passes (scene, lighting, post effects) that are not directly copied to the headset. Those passes use the finer rate of both eyes per tile. Set `false` to foveate only the final eye image, as in 0.1.0. |
| Foveation | `Size1x1` | `0.25` | Inner full-quality region size (0 to 1); ellipse uses width/height-relative diameters, circle uses height, square uses height-relative side length. |
| Foveation | `Size2x2` | `0.55` | Outer size of the medium-quality region (0 to 1); must be at least `Size1x1`. Outside it, shading uses 4x4. |
| Foveation | `Shape` | `circle` | `circle`, `square`, or `ellipse`. Square uses side length; ellipse uses eye-width-relative horizontal diameter and eye-height-relative vertical diameter. |
| Debug | `DrawOutline` | `false` | Draw the red 1x1 boundary and orange 2x2-to-4x4 boundary. |
| Scissor | `Enabled` | `true` | Four-edge crop. Check the visible edges in the headset and reduce the edge values if content is cut off. |
| Scissor | `Top` | `0.30` | Fraction of eye-image height cropped from the top when scissor is enabled (0 to 0.49). |
| Scissor | `Bottom` | `0.30` | Fraction cropped from the bottom (0 to 0.49). |
| Scissor | `LeftEyeLeft` | `0.10` | Left eye's outer/left edge, fraction of that eye's image width (0 to 0.49). Beta.9+. |
| Scissor | `LeftEyeRight` | `0` | Left eye's nose-side/right edge (0 to 0.49). Beta.9+. |
| Scissor | `RightEyeLeft` | `0` | Right eye's nose-side/left edge (0 to 0.49). Beta.9+. |
| Scissor | `RightEyeRight` | `0.10` | Right eye's outer/right edge (0 to 0.49). Beta.9+. |
| LensMask | `Enabled` | `true` | Skip rendering the image corners outside an ellipse, which the headset lenses hide. Experimental; check the edges in the headset. |
| LensMask | `Size` | `1.15` | Kept ellipse diameter relative to eye-image width/height (0.5 to 1.5). `1.0` touches all four edges and skips about 21% of pixels; `1.41` skips none. Increase it if black corners are visible. |
| Performance | `TurboMode` | `false` | Experimental one-frame OpenXR wait overlap. Enabled by default in 0.1.0; off by default since it showed no gain in GPU-limited tests. Restart to change. |
| OpenXR | `DisableLayers` | `*` | Implicit OpenXR layers to turn off for BeamNG only: `*` (all, default), comma-separated names, or empty to keep every layer. See [Other OpenXR layers](#other-openxr-layers). |
| Renderer | `API` | `d3d12` | `d3d12` starts BeamNG with `-gfx d3d12`, the game's VR default since 0.40. Foveation (fixed or eye-tracked) uses D3D12 VRS Tier 2 there; scissor, lens mask and outline also work, and `AllPasses` does not apply. `vulkan` starts `-gfx vk` with the original Vulkan layer. See [Direct3D 12](#direct3d-12). |
| Renderer | `RenderScale` | (game: `0.5`) | Direct3D 12 only: VR render scale before FSR upscaling, `0.25` to `1.0`, applied by a launcher-written Lua mod. `1.0` gives the sharpest picture; `0.67`-`0.8` is a middle ground. See [VR render scale](#direct3d-12). |
| Renderer | `GhostingFix` | `false` | Fixes BeamNG 0.40's right-eye ghosting by lining up the shared local exposure and bloom textures with each eye. Patches a copy of the game's `combinePass` shader into the user folder. See [Ghosting fix](#ghosting-fix). |
| Renderer | `VRDrawDistance` | `4000` | Experimental, Direct3D 12 and Vulkan: VR far distance in metres, `100` to `1000000` (game: `10000`), changeable live in game. `off` leaves the game's code untouched. See [VR draw distance](#direct3d-12). |
| Logging | `Level` | `info` | `off`, `errors`, `info`, or `debug`. Default is brief status/errors, not verbose diagnostics. |
| Tracking | `GracePeriodMs` | `30` | Hold the last valid gaze for this many milliseconds during temporary tracking loss (0 to 1000). |
| Tracking | `GazeRefreshMs` | `8` | Minimum CPU gaze polling interval (2 to 50 ms). This does not measure eye-to-display latency. |

Use a dot for decimals. Boolean values accept `true`/`false` or `1`/`0`; section/key names and shape values are case-insensitive. Put `;` or `#` comments on their own lines. Duplicate keys, unknown settings, empty files and invalid values are rejected. Omitted settings use the defaults above. Each layer loads the file once when first needed; editing a running game's file does not change its cached settings.

The launcher loads both layers; `[Foveation] Enabled=true` activates the per-eye VRS pipeline and eye sampling. It keeps lazy framebuffer creation and asynchronous updates enabled, stencil disabled, the selected logging level, and a 350 ms debug-outline pause after resolution changes. Legacy feature gates are internal details; users do not need to configure them. Eye-following foveation falls back to fixed center when valid gaze is unavailable after the grace period.

With the default `Shape=circle`, `Size1x1=0.25` makes the sharp circle's diameter 25% of eye-image height; `Size2x2=0.55` sets the medium-quality outer diameter to 55%. Shading uses 4x4 outside it. Ellipse instead scales each diameter to the corresponding eye-image width or height. Sizes do not resize the render targets. GPU savings depend on shaders and GPU bottlenecks; no measured FPS increase is claimed.

## Scissor crop

Scissor works in both VR modes: `vrs` (the default) and, since 0.4.4, quad views
(`quad`, see [Quad views](#quad-views-experimental)), where the cut edges are removed from the composed
eyes and the wide views render only the kept part. Scissor is enabled by default.
The two outer edges default to `0.10` (10%) and the two nose-side edges to `0`.

**In quad views, scissor is optional.** A well-configured quad view already renders
the edges cheaply (low-resolution, low-detail wide views), so cropping them saves
much less than in `vrs` mode and can be made redundant. It stays available for
maximum gain; set `[Scissor] Enabled=false` to keep the full field of view. Left/right refer to
the image as seen by that eye; they are not mirrored. Top/bottom remain shared.

For **outside-only** cropping, start with:

```ini
[Scissor]
Enabled=true
Top=0.30
Bottom=0.30
LeftEyeLeft=0.05
LeftEyeRight=0
RightEyeLeft=0
RightEyeRight=0.05
```

This leaves the nose-side edges untouched. To crop only near the nose instead,
set `LeftEyeLeft=0` / `RightEyeRight=0` and adjust `LeftEyeRight` / `RightEyeLeft`.
Inspect each eye separately in the headset and restart after each adjustment.
Do not keep a crop whose black border is visible during normal use.

`0.05` means 5% of image width for a horizontal edge. Top/bottom use image height.
With top/bottom 0.30 and only one horizontal edge at 0.05, approximately 38% of
each eye image remains. Cropping both horizontal edges at 0.05 leaves about 36%.
This area reduction is not a predicted FPS gain. Cropping does not cull scene
objects or change the camera projection.

**Upgrading:** beta.8's shared `Left` and `Right` keys are still accepted. An
omitted per-eye key inherits its corresponding shared edge when that shared key
is supplied; otherwise it uses the default in the table above. An explicit
per-eye key wins regardless of file order.
For example, `Left=0.10` with `RightEyeLeft=0` crops the left eye's outside by
10% and leaves the right eye's nose-side edge untouched. These legacy keys
are intentionally omitted from the new template. Update both DLLs and the
launcher together; older versions do not understand the new per-eye names.

## Scissor without VRS

```ini
[Foveation]
Enabled=false

[Scissor]
Enabled=true
```

These `Enabled` keys belong to different sections and do not conflict. Disabling
VRS disables its pattern generation, gaze sampling and upload gates. The OpenXR
layer still identifies eye images so crop settings can apply to the correct eye.
Missing `[Foveation] Enabled` keeps VRS enabled, preserving older INIs.

## Optional turbo

```ini
[Performance]
TurboMode=true
```

Requires the complete beta.10 package. Turbo starts the next runtime frame wait
in the background and can let CPU/render work overlap that wait. It does not
reduce CPU simulation work or GPU shading cost. It was on by default in 0.1.0 and is off by default since 0.2.0. It can be
used with or without VRS/scissor. Restart after changing it. Compare the same
scene with turbo off/on; check head movement, stutter and frame times, not just FPS.
It may interfere with motion reprojection. Set it back to `false` if pacing or
headset appearance worsens. No Turbo setting is added to the older beta packages.

## Logging

```ini
[Logging]
Level=off
```

- `off`: no Vulkan/OpenXR layer log output or layer log-file access.
- `errors`: errors and warnings only.
- `info`: brief status and errors (default, formerly internal level 1).
- `debug`: detailed diagnosis (formerly level 2); avoid it for performance comparisons.

Restart after changing the level. Existing files are not deleted. The logging
control applies to this project's two DLLs, not BeamNG, SteamVR or other layers.
`Diagnose-BeamNG-VRS.cmd` overrides the INI with debug logging to collect evidence.
Normal launch uses the INI. Disabling logs may reduce some overhead but no FPS
increase is established. Invalid INI errors still appear in the launcher.

## Direct3D 12

BeamNG 0.40 renders VR with Direct3D 12 and, by default, draws most of each eye's
scene at half the headset resolution before upscaling it. With `[Renderer]
API=d3d12` (default) the OpenXR layer receives the game's D3D12 device and applies
a shading-rate image (VRS Tier 2, 16-pixel tiles on tested GPUs) to every render
target with the eye image's shape at 12.5-100% of its size, so both the internal
render size and the full-size passes are covered. Passes whose eye-shaped target
is not the first one, and depth-only passes on an eye-shaped depth buffer (`M8.46`),
are covered too. The same `[Foveation]` sizes,
shape and rates apply, and `[Tracking]` gaze settings move the sharp region with
eye tracking. Both eyes share the game's intermediate targets, so each tile uses
the finer rate of the two eyes; the sharp region is the union of both eyes' regions.

**VR render scale (`M8.48`):** BeamNG 0.40 renders VR at 50% and upscales with
FSR 3. `[Renderer] RenderScale=` (0.25-1.0) changes that: the launcher writes a
small in-game Lua script to `%LOCALAPPDATA%\BeamNG\BeamNG.drive\current`
(`lua\ge\extensions\beamngVrs.lua`, started by `scripts\beamng_vrs\modScript.lua`) that sets `upscaleRenderScale` on BeamNG's two VR views (`oxrView0`, `oxrView1`)
whenever they appear, and puts it back within 2 seconds if the game lowers it. Comment the line out to restore the game's value; the
launcher then removes that part of the script, and deletes the script's files
(only those it wrote, listed in `settings\beamng_vrs_files.txt`) when
`VRDrawDistance=off` and `[VR] Mode=vrs` too. They are loose files, not a mod, so
BeamMP does not turn them off on servers. Versions up to 0.4.2 wrote a mod,
`mods\unpacked\beamng_vrs`; the launcher removes it. Foveation, the FOV
crop and the lens mask follow the new size on their own.

BeamNG's VR views use a fixed 10000 m far distance and ignore the level's
visible distance. A Lua far clip (`M8.49`) was tried and has no effect: BeamNG
does not use frusta set from Lua for VR. A leftover `FarClip=` line is ignored with a warning.

**VR draw distance (`M8.50`, experimental):** `[Renderer] VRDrawDistance=`
(100-1000000 metres, in practice no limit, default `4000`) lowers or raises that far distance with Direct3D 12
and Vulkan. Above 10000 m VR sees further than the game itself allows, which
helps on huge maps such as BeamNG Earth, where distant terrain visible on the
desktop disappeared in VR; it costs GPU and CPU time in proportion to what comes
into view. No setting or Lua reaches it, so when the game creates its OpenXR
instance the OpenXR layer scans BeamNG's executable in memory for the 10000 m
constant used by the code around the VR views (`oxrView`, `OpenXrHelper`) and
patches those places to the configured distance. The scan runs again at every
start, so game updates are picked up; the log shows `M8.50 VR far scan: ...`,
one `M8.50 site` line per place found (up to 60) and `M8.50 VR draw distance
4000 m: patched N of M sites`. With `VRDrawDistance=off` nothing is scanned or
changed; use it if the game misbehaves (wrong distance, missing scenery, crash),
for example after a game update.

**Changing it in game (`M8.51`):** the launcher adds two controls to its in-game
script in the BeamNG user folder (an app in `ui\modules\apps\BeamngVrsDrawDistance`); no hotkey is involved.

- **UI app "VR draw distance":** press Esc, open the UI apps editor, add the app
  and place it. Its slider goes from 100 m to 100 km on a logarithmic scale,
  so short distances keep fine steps (rounded to 100 m; it applies 0.3 s after
  you stop moving it); the buttons pick 500, 1000, 2000, 4000, 6000, 10k (the
  game's own distance), 20k or 50k.
- **Radial (quick access) menu:** Freeroam actions > **VR draw distance** offers
  the same presets, usable with a wheel in VR. The current value is highlighted.

Both write `settings\beamng_vrs_vr_draw_distance.txt` in the user folder
(`distance=2000` and `ini=4000`, the INI value of that launch). The OpenXR layer
checks the file about every 45 frames and rewrites the places it patched at
start; the log shows `M8.51 VR draw distance live: 2000 m`. The launcher passes
the file's path to the game (`BEAMNG_VRS_VR_DRAW_DISTANCE_FILE`).

The in-game choice is kept: at the next start the launcher reads the file and,
if its `ini=` matches the current `VRDrawDistance`, starts at the saved distance.
If you changed `VRDrawDistance` in the INI, the INI value wins and the file is
deleted. With `off`, the file is ignored and the app and menu are not added.
Live changes need a successful patch at start (`patched N` with N above 0).

**Measuring the gain (`M8.47`):** the log shows the GPU time of the game's
render queue every 900 frames, for example `M8.47 D3D12 GPU frames=900
busy=6.10 ms/frame (mod=0.05) submissions=12.0/frame vrs=on`;
`mod` is this mod's own GPU work (shading-rate uploads, lens mask, outline). The
debug outline costs GPU time, so turn `DrawOutline` off for measurements. Press **Ctrl+Shift+V** in VR
to pause or resume VRS without restarting; the debug outline disappears while it
is paused, and the next report (300 frames later) says `vrs=paused`. Compare the
two `busy` values in the same scene. Work on other queues (async compute) is not
counted.

**What limits the frame rate (`M8.52`):** the same line ends with the frame pacing,
for example `| frame=13.90 ms (sd 2.40, budget 11.11) cpu=13.40 wait=0.50 -> CPU-bound`.
`frame` is the time between two submitted frames, `sd` how much it varies from
frame to frame, and `budget` is the headset's display period (11.11 ms at 90 Hz). `wait` is the time the game was held in
`xrWaitFrame` by the runtime, and `cpu` is the rest of the frame (the game's own
work, including waits on its GPU work). The verdict:

- `on target`: the headset's rate is reached; anything below the budget is headroom.
- `GPU-bound`: GPU `busy` uses 85% or more of the budget. Crop, foveation, a lower
  draw distance or render scale raise the frame rate.
- `FPS-capped`: the frame rate is flat (`sd` under 5% of `frame`) below the
  headset's rate while the GPU has room, so a frame limiter holds it there,
  usually BeamNG's own FPS limiter. The line adds the rate and what to check, for
  example `-> FPS-capped at 75 fps, headset 90 Hz`. Raise the limit to the
  headset's rate or above. If it already is, set it to another value (120) and
  back: one user's limit of 90 stuck at 75 until they did. A steady half or third
  of the headset's rate is reported as `runtime-bound` instead (reprojection).
- `CPU-bound`: the game's own work uses 85% or more of the budget while the GPU has
  room. GPU savings don't raise the frame rate; lower CPU-heavy game settings
  (traffic, dynamic reflections, mirrors) instead, or spend the spare GPU time on
  `RenderScale`.
- `runtime-bound`: neither side is busy, yet frames are slow. The runtime or
  compositor holds the game back: reprojection at half rate, or streaming
  (Virtual Desktop, Air Link) encoding.

`[Scissor]`, `[LensMask]` and `[Debug]` also work with Direct3D 12 (`M8.43` lines):

- **Scissor** (`M8.44` FOV crop): the margins are removed from the field of view
  that `xrLocateViews` reports and from the recommended eye-image size, so BeamNG
  renders only the kept part of each eye in every pass, compute and FSR
  included. The headset compositor places the smaller views by their reported
  field of view, so nothing moves; the removed area is simply not shown.
  `[Foveation]` sizes stay relative to the full eye (`M8.45`), so the sharp
  area covers the same part of the lens with or without the crop. Each
  eye uses its own margins (`LeftEyeLeft` and so on). Clipping the game's
  scissors saved nothing on D3D12, because BeamNG 0.40 sets its scissors through
  a path the layer does not see. Because the targets serve both eyes,
  rendering keeps what either eye needs (with the defaults, only `Top` and
  `Bottom` save work there); each eye's own edges, `LeftEyeLeft` included, are
  then cleared to black on its final image.
- **LensMask**: tiles entirely outside the lens ellipse get the coarsest
  shading rate, and the corners are cleared to black on each final eye image.
  The ellipse stays relative to the full eye image when Scissor crops the view.
  Unlike Vulkan, there is no depth stamp, so geometry there is still drawn at
  the coarse rate.
- **DrawOutline**: the red 1x1 and orange 2x2 boundaries are drawn on each final
  eye image at that eye's gaze position, on the tile grid of the game's internal
  render size. It needs foveation to be enabled.

A GPU without VRS Tier 2 keeps normal rendering and logs
`M8.42 D3D12 foveation unavailable`; the FOV crop and the black lens corners still work. `Diagnose-BeamNG-VRS.cmd` also logs the VRS
tier and the render-target sizes the game binds per frame (`M8.41` lines).

## Quad views (experimental)

`[VR] Mode` picks how BeamNG-VRS speeds up VR (Direct3D 12 only for the quad modes):

| Mode | What renders |
| --- | --- |
| `vrs` (default) | The normal eyes with variable-rate shading, scissor crop and lens mask. |
| `quad` | Each eye renders only a small sharp focus view (`[QuadViews] FocusWidth`/`FocusHeight` of its field of view) that follows the gaze, or stays centred without eye tracking. One wide, low-resolution view per eye, at that eye's position, fills the rest. The OpenXR layer blends them into full-field-of-view eye images. |
| `quad-black` | The same focus views with black around them and no wide views, so there is no wide-view cost. |

Spaces, `-` and `_` are ignored, so `Mode=quad views` also works. The earlier names `triple` and `triple-black` still work and mean `quad` and `quad-black` (triple view, one wide view shared by both eyes, was removed: its flat periphery felt jarring in motion). The `[TripleView]` section with its Sharp/Middle keys is still accepted. In the quad modes, `[Foveation]` and `[LensMask]` are not used. `[Scissor]` (0.4.4+) cuts the same edges from the composed eyes: the headset shows black there as in vrs mode, the wide views cover only the kept part (smaller field of view and fewer pixels, same sharpness) and the focus view stays inside it. A wide view's frustum is symmetric, so only edges cut on both opposite sides shrink it (by default top and bottom; the 10% outer-side cuts are just not shown).

### Headsets with and without eye tracking

The layer asks the OpenXR runtime when VR starts whether the headset tracks the eyes (`XR_EXT_eye_gaze_interaction`). The layer log says what it found (`M8.61`):

- **Eye tracking:** the focus view follows the gaze at `FocusWidth` x `FocusHeight`.
- **None, or `FollowGaze=false`:** a fixed focus view of `FixedWidth` x `FixedHeight`. It is larger because it cannot follow the eyes, so it costs more GPU time. It points straight ahead of the wearer in both eyes, also with angled (canted) displays.
- **Reported but silent** (turned off, not allowed or not calibrated): after 15 seconds without a gaze the focus view widens to the fixed size at its small render size, so it is softer. The first gaze brings the small view back. For a sharper fixed view set `FollowGaze=false`.

The launcher's in-game script creates the wide views, with the same near plane and draw distance as the eyes (a live change from the VR draw distance app or radial menu reaches them within a frame) (see the render scale section above; it also runs on BeamMP servers). Without it, for example when BeamNG is started without the launcher, the surround stays black, as with `quad-black`. Each extra view costs the game a mostly fixed amount of GPU time (about 2.5 ms each on an RTX 5090), so a lower `WideResolution` saves only a little.

`[QuadViews]` keys: `FocusWidth`, `FocusHeight` (0.1-1, default 0.35), `Shape` (`circle` or `rectangle`), `Feather` (0-0.5, default 0.30), `FollowGaze` (`true`: follow the eyes when the headset has eye tracking, otherwise a fixed focus view; `false`: always fixed), `FixedWidth`, `FixedHeight` (the fixed focus view's size, 0.1-1; default `auto` = 0.5, or `FocusWidth`/`FocusHeight` if larger), `GazeDeadZone` (degrees, 0-10), `WideResolution` (the wide views' size as a share of the headset's per-eye resolution, 0.1-1, default 0.25; the layer reads the headset resolution when VR starts and logs the result), `WideWidth`, `WideHeight` (optional fixed size in pixels, 256-4096, used only when both are set; they override `WideResolution`. The right eye's view is two rows taller so the layer can tell them apart), `WideFov` (`auto`, the default, sizes it to the headset at VR start; or horizontal degrees, 30-150) `HalfRate` (`off`, the default, `on` or `auto`: draw each wide view every other frame, the eyes taking turns, and turn the older picture to the current head direction; `auto` does so only while the game's GPU time is above 82 % of the frame time, and stays off when a frame generation layer hides that time. Ctrl+Shift+V switches it in the headset) and `WideDetail` (`full`, `medium` (default) or `low`: the detail drawn in the wide views only, scaled from BeamNG's own graphics settings. `medium` halves model detail, grass and shadow map resolution, doubles the smallest drawn mesh size in pixels; `low` quarters model detail and shadow resolution, drops grass and culls small meshes four times as early. Both turn off live (dynamic) reflections and mirrors in the wide views (the focus view still shows the mirrors). Each wide view repeats the game's draw calls, so lower detail mostly saves CPU time). The layer log has `M8.55` lines for the mode, the focus views, the output swapchains and the wide views' render targets; beamng.log has `BeamNG-VRS quad views` lines with camera diagnostics.

## Ghosting fix

`[Renderer] GhostingFix=true` (off by default) fixes the right-eye ghosting of BeamNG
0.40 VR: dark or bright shapes from the other eye's picture, offset sideways.
The game builds its local exposure textures (`LocalTonemapBlurredLogLum`,
`LocalTonemapBilateralGrid`) and bloom from one eye and reuses them for the
other eye. Neither the console nor Lua can reach a per-eye switch: each view's
`cacheRenderState.localTonemap` only holds the manual exposure settings.

The fix keeps local exposure and bloom; it only changes where the combine pass
reads them. Each eye compares its own picture with the shared blurred
luminance at 32 probe points and 48 candidate sideways shifts (up to 16% of the
image width), keeps the best match, and reads local exposure and bloom at that
shift. The eye the textures were built from, the desktop, and any future game
version that builds them per eye all measure a shift of about 0 and look stock.
Because the shift is measured, it works with any headset FOV and with the FOV
crop. Near objects (the cockpit) can still be slightly off, because one shift
is used for the whole picture. The bilateral grid limits how visible that is.

BeamNG ignores shaders inside mods, but it loads loose files from the user
folder. At each start, the launcher reads the game's own
`shaders\common\postfx\hdr\combinePass.cs.hlsl`, inserts
`BeamNG-VRS\GhostingFix.hlsl`, and writes the result to
`%LOCALAPPDATA%\BeamNG\BeamNG.drive\current\shaders\common\postfx\hdr\combinePass.cs.hlsl`.
The game caches compiled shaders by file name, so `temp\shaders` is deleted
whenever the written file changes, and the first start after that loads slower.
A few more cases:
- If a game update changes the lines the patch anchors on, the launcher warns
  and writes nothing.
- If another mod already put a `combinePass.cs.hlsl` there, the launcher leaves
  that file alone.
- `GhostingFix=false` removes the file, but only one the launcher wrote.

Set `VRS_STEREO_DEBUG 1` in `GhostingFix.hlsl` to
draw the measured shift as a green bar at the top of each eye.

## Other OpenXR layers

Overlays, toolkits and streaming add-ons often install *implicit* OpenXR API
layers, which the OpenXR loader puts into every VR game. They sit above this
project's layer, closest to the game, so BeamNG-VRS cannot filter what they
receive. If one of them fails, for example because it does not support the
game's graphics API, BeamNG cannot create its OpenXR instance or session and
stays on the desktop.

By default every implicit layer is turned off for BeamNG (`DisableLayers=*`,
also used when the setting is omitted). To keep one you rely on, list only the
layers to turn off, or leave the value empty to keep all of them:

```ini
[OpenXR]
DisableLayers=XR_APILAYER_EXAMPLE_overlay, XR_APILAYER_EXAMPLE_toolkit
```

The launcher reads the installed implicit layers from
`HKLM` and `HKCU\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit` and sets each
listed layer's own `disable_environment` variable in BeamNG's process only.
Nothing in the registry changes and other games keep the layers. `*` turns off
every implicit layer; use it once to check whether a layer is the cause, then
name only the one you need off. `Diagnose-BeamNG-VRS.cmd` and
`Launch-BeamNG-VRS.ps1 -CheckOnly` print each layer's name and whether it is
active, off in the registry, or disabled for BeamNG. Diagnostics also set
`XR_LOADER_DEBUG=info`, so the saved log shows the layer chain and the
`xrCreateInstance` result. The setting applies only when BeamNG is started by
this launcher.

## BeamMP (multiplayer)

`BeamMP-Launcher.exe` starts BeamNG itself, so the game it starts does not get
the settings this launcher gives the game (the layer path, the INI path and the
OpenXR layer choices above). Start `Launch-BeamMP-VRS.cmd` instead: it runs
`Launch-BeamNG-VRS.ps1 -BeamMP`, which prepares everything as usual and then
starts BeamMP with those settings and `-- -gfx d3d12` (or `-gfx vk`). BeamMP
passes its own settings and the arguments after `--` on to the game, including
when it restarts itself after an update.

- BeamMP is looked for at `%APPDATA%\BeamMP-Launcher\BeamMP-Launcher.exe`, the
  installer's default. For another folder, add
  `-BeamMPLauncher "D:\path\BeamMP-Launcher.exe"` after `-BeamMP` in the CMD.
- BeamMP starts the game from the folder in its own settings
  (`%LOCALAPPDATA%\BeamNG\BeamNG.Drive.ini` or the registry), so with two
  BeamNG installs, extract BeamNG-VRS into the one BeamMP uses.
- On a server, BeamMP turns off every mod the server does not list. The
  launcher's in-game script (`RenderScale`, the VR draw distance app and radial
  menu entry, the quad views' wide views) is written as loose files in the user
  folder rather than as a mod, so it keeps working there.
- `-CheckOnly -BeamMP` also checks that BeamMP was found.

## Existing developer launch scripts

Existing `BEAMNG_VRS_*` and `BEAMNG_EYE_*` process environment variables continue to override corresponding INI values. The public launcher clears these project-specific settings only in the child process, so its INI is authoritative and the parent shell remains unchanged. The old `BEAMNG_VRS_CENTER_RADIUS` and `BEAMNG_VRS_MID_RADIUS` variables map to `Size1x1` and `Size2x2`; their names remain for compatibility, while their values represent diameters.

For custom layer-loading setups, the DLLs prefer `BeamNG-VRS.ini` in the parent of their module folder, with a fallback to an older copy beside the modules if the root file is absent. `BEAMNG_VRS_CONFIG` selects a different absolute file path, including Unicode paths. The public launcher explicitly selects the root file. Without a file, the old environment-only behavior is retained. Invalid files disable the INI activation gates and emit a debugger diagnostic; existing environment overrides still take precedence. The packaged launcher instead rejects the file before launch and displays the parser error.
