# Options for immersive performance beyond the lifted code

Written 2026-11-10 alongside `docs/perf/LOG.md`. Nothing here is implemented. Items marked *read* come from
reading the code, *measured* from the M1 benchmark, *idea* is untested.

## What the measurements say first

On the M1 at 1280×720 the frame is limited by the game's main thread running lifted code (79% of its on-CPU
time); DXVK's front end is about 3% of it, and DXVK's own threads use under a quarter of a core (*measured*).
The M2 headset adds a compositor and a weaker GPU than the iPad, so the GPU may matter more there, but any
stereo design that makes the game simulate or submit the scene twice per displayed frame pays on the thread that
is already the limit.

## The goal, and the path I'd take to it

Pass/fail for the project (2026-11-10): the game is comfortably playable on the M2 Vision Pro in 3D
Pass/fail for the project: the game is comfortably playable on the M2 Vision Pro in 3D
immersive with head tracking. "Comfortable" in a headset mostly means three things: the world stays still when
the head moves (the compositor redraws at the display's 90 Hz with the newest head pose, whatever the game's
frame rate), both eyes get a new image every displayed frame, and the game itself stays near 60 fps.

Three ways to get the second eye, cheapest for the game first:

| | Game CPU | GPU | Per-eye rate | Engineering | Main artefact |
|---|---|---|---|---|---|
| **A. Depth reprojection** (section 0) | one mono frame | mono frame + a small warp pass | display rate | moderate, mostly in our own compositor code | stretching at depth edges; HUD and transparent effects need care |
| B. Per-eye draws in DXVK (section 1) | one mono frame | about 2× scene | game rate | large, inside vendored DXVK | screen-space effects slightly off |
| C. Alternate-eye camera hook (the old plan's M3) | one frame per eye | one frame per eye | half the game rate | moderate, in guest hooks | eye-to-eye lag in motion; 40 fps becomes 20 per eye |

I'd build **A first**. It is the only one whose cost doesn't land on the game's main thread or double the GPU
scene, it gives head *translation* as well as rotation for free, and its pieces are ones the plan already needs
(the present tap, the 90 Hz compositor loop, the head-rotation camera hook). B is the upgrade if A's artefacts
bother; C stays as the fallback that needs no depth.

## 0. Depth reprojection: one mono frame, two eyes drawn in the compositor (*idea*, pieces *read*)

The game renders one frame as now, with a field of view wider than the headset shows and the camera turned by
the head's rotation (the old plan's M3a hook, since built as head steering). The frame's colour **and depth** go to the compositor through the
present tap. Each compositor frame (90 Hz) draws that frame as a depth-displaced grid mesh, once per eye, from
each eye's real view and projection for the newest head pose, and writes its depth so visionOS's own
reprojection keeps working. Head rotation and translation between game frames, and the offset between the
eyes, all come out of the same draw.

- **Depth source:** the plan notes the game creates a readable INTZ depth texture; the D3D9 bridge can find the
  depth buffer bound for the scene, and the tap exports it the way it exports colour. Needs the camera's near
  and far planes and field of view, which sit in the NiCamera the plan already located.
- **Cost:** a grid of a few tens of thousands of triangles per eye, textured, at 90 Hz. No game CPU.
- **Artefacts and their usual fixes:** surfaces revealed at depth edges are stretched (keep the eye separation
  modest, render the mono camera between the eyes); the HUD and menus have no useful depth (draw them to their
  own panel, which the plan already wants via `hud_screen.cpp`); particles, water and other blended effects sit
  at the depth of what is behind them.
- **Can be judged without the headset:** dump colour and depth for a few frames on the Mac build, then render
  the two eye views offline and look at them side by side. That is the next step here.

## 1. Stereo without a second game pass: per-eye draws inside DXVK

The old plan's M3 rendered alternate eyes through a camera hook, which halves each eye's frame rate. The alternative
is what NVIDIA 3D Vision Automatic did for D3D9 games: the game renders one mono frame, and the graphics layer
issues each scene draw once per eye with the vertex shader shifting clip-space x by
`eye * separation * (w - convergence)`. The game thread's cost doesn't change; the replay runs on DXVK's
command thread and the GPU.

What our DXVK 1.9.2 offers (*read*, by a read-only study of what is now `third_party/dxvk`):

- **Where the shift goes:** `src/dxso/dxso_compiler.cpp` `emitVsFinalize()` (line 3914), between
  `emitLinkerOutputSetup()` and `emitVsClipping()`; the fixed-function vertex shader
  (`src/d3d9/d3d9_fixed_function.cpp`) needs the same patch.
- **How the eye reaches the shader:** the push-constant block `D3D9RenderStateInfo` (`src/d3d9/d3d9_state.h:33`)
  has room for eye sign, separation and convergence, and can change per draw inside a command-stream lambda.
  Spec constants would recompile pipelines per eye.
- **Mechanism:** duplicate each scene draw in the five Draw lambdas of `d3d9_device.cpp`, the second time bound
  to a twin of each back-buffer-sized render target and depth buffer. Twins rather than a double-wide target,
  because post passes compute UVs over the whole texture. Vulkan multiview isn't used anywhere in this DXVK and
  would need layered targets that the translated `sampler2D` shaders can't read.
- **Present:** `dxvk_present_tap_frame` carries one image; it would carry two.

Risks: effects that rebuild position from depth with the mono projection (water, fog, imagespace) will be
slightly off; the HUD and full-screen passes must be recognised and left unshifted; the game culls for one
camera, so the field of view has to be widened and cropped; GPU scene cost roughly doubles. Not verified:
Skyrim's real render-target sizes and pass order, and MoltenVK's feature set on visionOS.

This keeps the plan's head-rotation camera hook and pose-tagged reprojection, and replaces only the per-eye
frustum hooks. It is a large change to vendored DXVK (seven areas), so it wants its own milestone and a
prototype on the Mac first: a side-by-side window is enough to judge the artefacts.

## 2. Thread scheduling on the headset (*idea*, cheap to try)

Guest threads are plain pthreads with no QoS class, and `SetThreadPriority` is a no-op
(`runtime/kernel32.c:455`). The M2 has four performance cores; the game's main thread, two busy workers and
DXVK's two threads already fill them, and nothing tells the scheduler which matter. Give the presenting thread
and DXVK's threads `QOS_CLASS_USER_INTERACTIVE` and map the game's own `SetThreadPriority` calls onto QoS
classes. Measure on the headset; the M1 result won't transfer.

## 3. Loading-time spin (*measured*, not yet addressed)

For the first 30 s of a run most CPU time is `swtch_pri`, i.e. `Sleep(0)`/`sched_yield` loops (the brief's
spin-wait). It doesn't appear once in the world on the M1, so it costs loading time, heat and battery rather
than frame rate. A short real sleep after a few consecutive yields is the usual fix.

## 4. Render scale and upscaling (*idea*)

If the headset turns out GPU-bound in immersive mode: render below the panel's angular resolution and upscale
in the compositor pass (MetalFX spatial needs no motion vectors), and use the compositor's foveation with a
rasterization rate map, as the old plan noted for its M2 cinema screen.

## 5. Compiler-level work still open (*idea*)

ThinLTO (inlining across the 140 generated files removes spill/reload pairs at direct calls), profile-guided
optimisation, and a linker order file built from a profile to keep the hot few megabytes of the 110 MB of code
together. Each needs a 20-minute build per try on the M1.

## Headset GPU log lines (stage 0 of #23: measure before optimising)

Two lines report GPU cost on the headset. Neither had ever been read from a headset run when they were added.

- `immersive: compositor gpu X ms per frame, p95 Y ms, max Z ms`, every 5 s, from `ImmersiveScreen.swift`. The
  compositor's own command buffers, `gpuEndTime - gpuStartTime`. Mean is exact; p95 is read from a 0.25 ms
  histogram (rounded up to the bin edge, never above the max); the max is exact.
- `immersive cadence: N game frames over 900 refreshes; held 1: …; replaced unseen: U; game gpu latency mean X ms,
  max Y ms`, every 900 refreshes, from `ipad/immersive_bridge.mm`. The latency is the time from the game handing a
  frame to the tap (inside Present) to the first compositor refresh that finds it finished. It is an upper bound
  on the game frame's GPU time: it also includes DXVK's command thread recording and submitting the frame (the
  tap fires on the game thread as soon as the frame is queued to that thread, before its commands reach the GPU),
  the GPU working through the compositor's own queued work, and rounding up to the next refresh (about 11 ms at
  90 Hz). Frames pushed out of a full mailbox before any refresh polled them are not counted. The suffix is absent
  when no frame was observed in the window.

Read them together: if the game latency is far above the compositor's GPU time, the game's frame is the slow part,
on the GPU or on DXVK's command thread; the line alone does not say which.

For the compositor cost switches below, four more lines from `ImmersiveScreen.swift`:

- `immersive: drawable: colour WxHxL …, depth WxH …, N views, viewports WxH …`, when it changes (at most 8 times):
  the size of what the compositor actually draws into, per texture (L is the texture's array length) and view.
- `immersive: rate maps: screen WxH, physical WxH WxH; …`, when foveation is on (`LB_FOVEATION=1`) and the maps
  change (at most 8 times): each rasterization rate map's screen size and the physical size of each of its layers,
  which is what the fragment stage pays for.
- `immersive: compositor passes: vertex X ms, fragment Y ms per frame (mean), max V / F ms, N frames, M unreadable`,
  every 5 s, only with `LB_IMMERSIVE_PASS_TIME=1`: the eyes' passes timed at the stage boundaries with a Metal
  counter sample buffer, summed over a frame's passes. GPU ticks are converted with two GPU timestamp readings
  against the wall clock. On a tile-based GPU the two stages of a pass overlap, so they need not add up to the
  pass, and the whole-buffer line above stays the total. Logs `pass time: this GPU takes no timestamps at stage
  boundaries` if it can't.
- `immersive: eye from the rays' origin: X mm (mean), max Y mm`, every 5 s while depth is on: how far the eye is
  from where the mesh's rays start, which is what the per-pixel search corrects and where a coarser grid
  (`LB_IMMERSIVE_GRID`) shows its differences (larger above about 30 mm in the reference).

## Compositor cost switches

The compositor redraws both eyes at every refresh from the newest game frame (`ImmersiveScreen.swift`). These
switches cut what one refresh costs without meaning to change the picture; each is off unless set, and with all
of them unset the compositor draws as before. `tools/compositor_reference.py` (numpy, no GPU) compares each with
the unswitched path on a capture; `tools/immersive_shader_check.swift` times them on a Mac. None has been timed
or looked at on the headset yet.

| Switch | What it does |
|---|---|
| `LB_IMMERSIVE_REFINE_EXIT=px` | The per-pixel depth search (`LB_IMMERSIVE_REFINE` steps) leaves a pixel as soon as a step moves the game pixel it shows by less than px game pixels (try 0.25) without leaving the depth texel that step read. Without it every pixel runs every step and one more depth fetch for the final test. In the reference, on two captures with foliage and the eye 10 to 100 mm from where the frame's rays start, 58 to 89% of pixels left after one fetch, depth fetches per pixel went from 5 to between 1.15 and 1.61 at 4 steps (3 to between 1.13 and 1.49 at 2), and at most 0.001% of pixels showed a game pixel more than a quarter pixel away from the one they show without the switch. Logged as `per-pixel depth search: stops once a step is under …`. |
| `LB_IMMERSIVE_SEED=1` | With the per-pixel search on. The mesh has 345,600 triangle corners an eye, and without the switch the vertex shader runs for each of them at every refresh and makes 15 depth fetches each time, although the depth changes only when the game hands over a frame. With it, one small pass per game frame (and per eye's depth in stereo) writes the depth each of the 58,101 grid vertices needs into a 321x181 `R32Float` texture, and the mesh is drawn through an index buffer: each vertex is shaded once and reads one texel. The texture holds the depth as D3D wrote it (the nearest of the same five taps), so the vertices land where they did; the reference finds every triangle corner bit for bit the same. With the search off (`LB_IMMERSIVE_REFINE=0`) the switch does nothing: the mesh there flattens triangles across depth edges, which needs the whole triangle at each corner. Logged as `mesh seed on: …`; `mesh seed: unavailable; drawing the mesh without it` if the pass or its pipelines cannot be made. |
| `LB_IMMERSIVE_GRID=<columns>x<rows>` | The depth mesh's size, default 321x181 (a vertex every 4 game pixels at 1280x720). `161x91` has a quarter of the vertices. It is **not** the same picture: the mesh decides which surface a pixel's search starts on, and on thin alpha-tested foliage a coarser mesh starts some pixels on the wrong side. In `tools/compositor_reference.py` on two 1280x720 captures with the search at 4 steps, 161x91 moved 0.003-0.85% of pixels by more than one game pixel (more with larger head offsets), and against a ray-walked truth it added up to +0.07% wrong pixels at 10-32 mm head offsets but +0.23% at 100 mm on one capture, past the reference's 0.2% tolerance; on a synthetic scene of 1-pixel needles, +1.1%. Judge it on the headset on foliage. Logged as `mesh grid …`. |
| `LB_FRAME_REPEAT=1` | Sets the layer's `minimumFrameRepeatCount` to 1 once the game is presenting: each compositor frame is shown for two display refreshes, so the compositor runs at 45 Hz on a 90 Hz display and every pass costs half as much per second. The reprojection then corrects to a pose up to 22 ms old instead of 11, which the headset has to judge. Only 1 is taken: the bridge's display tick paces the game in whole compositor frames, and a 45 fps game is then one frame a tick (the bridge's cadence log, which counts compositor frames, covers twice the time). The two per-frame easings (the head-locked screen's follow) are converted so they ease at the same speed per second. Logged as `frame repeat: each frame shown for 2 refreshes …`, then every 5 s `frame repeat: frames X ms apart (mean), Rx the display's P ms`, with `(expected 2x: not paced as asked)` when the ratio is off by more than 0.25. |

## Live stereo switches (headset session stereo-1)

Live single-pass stereo is what option B above became: DXVK renders each scene draw into two image layers with
Vulkan multiview, one per eye. These are the switches that turn it on and the lines they log. All are read
once, at launch, from the environment or `Documents/SkyrimNative/launch-env.json`. Nothing changes while they are unset.

| Switch | Read by | What it does |
|---|---|---|
| `LB_STEREO_EYE_UNITS=d` | runtime, DXVK | Half the eye separation in game units (2.24 is 32 mm at 70 units per metre, also the compositor's default). **Live stereo needs it**: without it the runtime never sets eye offsets or eye matrices, so both layers get the same picture and `LB_EYE_VIEWS`/`LB_EYE_LATE` do nothing. Logs `stereo: live single-pass stereo, d <d> units`. |
| `LB_STEREO_MULTIVIEW=1` | DXVK, runtime | Single-pass stereo. Render targets of the back buffer's size, and depth-stencils at least that size, get a second layer, and passes whose attachments all have two layers draw with view mask 0b11. Each frame the runtime gives view 0 the left eye and view 1 the right eye. Also turns `LB_DEPTH_COPY` on. On a Vulkan device without multiview or without layered rendering (`maxFramebufferLayers < 2`, for example the visionOS simulator) it falls back to mono: DXVK logs `D3D9: LB_STEREO_MULTIVIEW=1 but the Vulkan device has no multiview` (or `… no layered rendering …`) and renders one layer, the runtime applies no eye offset (logging `stereo: LB_STEREO_MULTIVIEW=1 but the device renders mono` when live stereo or eye views would have used it), `LB_DEPTH_COPY` stays off by default and `LB_EYE_VIEWS` has no effect. |
| `LB_STEREO_PRESENT=1` | DXVK | With `LB_STEREO_MULTIVIEW=1`: the back buffer gets two layers too, so the final composite and the interface render both eyes, and the present tap hands both pictures and depths to the compositor (`texture_eye2`). Without it the compositor gets only layer 0 (the left eye) and makes the right eye from it, as in mono. Logs `immersive: stereo frames: each eye draws its own picture (eye units <d>)` at the first stereo frame. |
| `LB_EYE_VIEWS=1` | compositor, runtime | With `LB_IMMERSIVE_HEAD=1` and `LB_STEREO_MULTIVIEW=1`: each eye is rendered through the headset's own eye frustum and from that eye's own position (`skyrim_stereo_set_eyes`). The frusta are clipped to the game's own frustum less `LB_EYE_MARGIN` degrees per side (default 2), or to `LB_EYE_WINDOW=<x>x<y>` (tangents). Logs `immersive: eye views on: …` once, and `immersive: eyes: tangents L … R …; raw L … R …; eye x … m, … units/m` each time the eyes change. The `raw` values are the headset's real tangents; the first pair is after clipping. Menus and lost tracking go back to the game's frustum (`immersive: eyes dropped: …`). Without live single-pass stereo (including DXVK's mono fallback) the game keeps its own frustum and field of view (`eye views: no live single-pass stereo; the game keeps its field of view`). |
| `LB_EYE_LATE=1` | runtime | With `LB_EYE_VIEWS=1`: at each frame's first main-scene draw, the eyes are turned from the game camera toward where the head points now. The turn is at most `LB_EYE_LATE_MAX` degrees each in heading and pitch (default 2, the compositor's margin), and the far plane is pushed out to match. Logs `eye views: late eyes, up to 2.0 degrees toward the head` once, then every 300 frames `eye views: late eyes: head <h>/<p> deg from the camera, applied <h>/<p>`. The compositor reports what is left to correct every 5 s: `immersive: eye views: shown <mean> deg from where the picture was rendered looking (mean), max <max>`. While it is requested but doesn't apply, every 300 frames: `eye views: late eyes requested but inactive in N of 300 frames: <reasons with counts> (largest render target last frame WxH fmt F ds D; back buffer WxH; draws last frame: <class>=<n> …)`. The reasons: no main-pass draw, no live eye matrices, no eyes from the compositor, menu open, no world camera, no head pose, camera pitch too steep, no valid frustum. |
| `LB_STEREO_HUD_DEPTH=m` | runtime | Live stereo: interface draws (pass class ui: HUD and menus) at m metres, default 2, instead of at infinity. |
| `LB_STEREO_DEBUG_HUD=x` | runtime | Checks only, live stereo: the interface in view 1 (the right eye) alone is moved left by x/2 of the picture's width (x in clip units; 0.3 moves it 15%). The left eye is untouched, so a capture shows which eye it really holds. Needs the world camera (in game, not the main menu). |
| `LB_TAP_SHOT=F[,F...]` | compositor | Writes each eye's picture as the compositor is handed it (the present tap's Metal views, `ipad/tap_shot.mm`) to the save folder: `tap-<frame>.bmp` (layer 0, left eye) and in stereo `tap-<frame>-layer1.bmp` (right eye), frames numbered as `LB_SHOT` numbers them. A wanted frame that is never shown is taken from the next one shown, and the files keep the wanted frame's number; if several wanted frames fall into one shown frame, the files take the last one's number and each earlier one logs `LB_TAP_SHOT frame <F>: not shown on its own; captured with frame <shown> as tap-<last>`. Logs `LB_TAP_SHOT frame <shown> (asked <F>) layer N (… eye) WxH, blit wait <ms> ms -> <path>`, with ` (write failed: <reason>)` if the file could not be written. Frames whose tap image is not BGRA8 are skipped with a log line. Use it for device stereo checks: `LB_SHOT`'s `shot-<frame>-layer1.bmp` returned layer 0 on the headset (#42). |
| `LB_DEPTH_COPY=0/1` | runtime | The game draws the whole scene a second time into an R32F colour target only to have its depth. Instead, at that pass's first draw the main pass's depth-stencil is copied into the target (every layer) and the pass's draws are skipped. First-person depth draws still run. Default: on with `LB_STEREO_MULTIVIEW=1` when the device renders stereo, off otherwise, and always off with `LB_SKIP_SCENE_DEPTH=1` (logs `LB_DEPTH_COPY: off, LB_SKIP_SCENE_DEPTH=1 removes the pass it copies`). Logs `LB_DEPTH_COPY: the R32F depth pass is a copy of the main pass's depth`. |
| `LB_STEREO_READS=<frame>` | runtime | Diagnostic, with `LB_STEREO_MULTIVIEW=1`: a read graph of the one-layer render targets, to find mono passes whose output a per-eye pass reads (the right eye then gets the left eye's picture of it). From frame `<frame>` on, for 8 frames in a row out of every 100, each Present logs `mvread <frame> <surface> <w>x<h> fmt=<n> usage=<x> layers=<n> read: <class>=<draws> … stages=<mask> vpos=<0/1> \| <class>=<draws> … copy=<n> prims=<n> ds=<0/1> vp=<w>x<h> from2=<0/1>` for each one-layer target sampled by draws into a two-layer target (readers, then this frame's writers: draws into it as colour target 0 or as a depth-stencil texture, and StretchRect copies into it; `from2=1`: a writer sampled or copied from a two-layer texture, so the target was made from the eyes' pictures and lost the right eye's; `not written this frame` means no draw or StretchRect wrote it, not that nothing did); `mvwrite …` for one-layer targets written but not read that way; `mvread1 <frame> <surface> <w>x<h> fmt=<n> by <target> <w>x<h> <class>=<draws>` for one-layer targets read by one-layer passes; `mvread2 <frame> <surface> <w>x<h> fmt=<n> <class>=<with vPos>/<without> …` for two-layer textures read by geometry draws into two-layer targets; `mvcopy2 …` for two-layer targets written by StretchRect (layer 0 only); and `mvdropped …` when a table was full. All faces and levels of a texture are one record; skipped draws are not recorded. The full description is above `stereo_reads_draw` in `runtime/d3d9_bridge.cpp`. Off by default (one branch per draw); it does not change the picture. Logs `LB_STEREO_READS: read graph of one-layer targets from frame <frame>`. |
| `LB_SKIP_RT=WxH[,WxH…]` | runtime | Diagnostic: skip every draw into a render target of one of those sizes (never the back buffer), to see in a screenshot what those targets add. `LB_SKIP_RT_FRAME=F` skips them on frame F only (numbered as in `LB_SHOT` and `LB_SKIP_DRAWS`, so `LB_SHOT=F` shows it), `LB_SKIP_RT_FMT=n` only in targets of D3DFORMAT n. The picture is wrong by design. Off by default (one branch per draw). Logs `LB_SKIP_RT: skipping draws into <n> target sizes`. |
| `LB_SKIP_SCENE_DEPTH=1` | runtime | Experimental, off by default; not for the headset yet. Makes the game take its own AMD/Intel hardware-depth path (RESZ into an INTZ texture, which DXVK implements) instead of drawing the scene again into the R32F target, so the lifted code skips that pass as well as its draws. Measured: the pass costs 0.48-0.50 ms of main-thread time per frame on the Linux build, 0.40-0.47 ms of it left with `LB_DEPTH_COPY`; paired on the M5 in live stereo against `LB_DEPTH_COPY=1`, the median main-thread work fell 0.23-0.55 ms per frame by phase, GPU time unchanged within the noise. Once a frame, at the resolve made with the main pass's depth-stencil bound, that depth is copied into an R32F texture of the runtime's own (back-buffer size, one more such texture's memory) and given to the compositor and `LB_SHOT` as the frame's depth, in first and third person alike; the game's R32F target is not used: tracked, it was lost in every third-person frame (most likely released) and third person never binds it. Turns `LB_DEPTH_COPY` off and the pass classes on. Logs `LB_SKIP_SCENE_DEPTH: the game resolves its depth buffer (RESZ) instead of drawing the scene again` at start, then `... the game resolved its depth (RESZ) at frame N: its depth pass is off` and `... the main pass's depth is copied for the compositor (from frame N)` once each, and `... made the WxH R32F depth copy for the compositor` each time the copy is made (at the first copy and after a Reset). Warns, the first time and every 600th time: `WARNING: N depth-pass draws into the R32F target` (the game still redraws), `N resolves at frame F, none with the main pass's depth-stencil bound` (no copy; also what an A8R8G8B8 scene target, `bFloatPointRenderTarget=0`, gives), `frame F drew a main pass but made no resolve`. Known effects (the M5): the hands' and weapon's depth is missing from the compositor's depth, since the late first-person pass no longer draws into the R32F target; in stereo the picture changes in both eyes (about 18% of pixels by more than 8 levels, against 2-6% between runs), not from the shadow mask's size. Also: the sun-shadow mask is drawn at full size (sharper, slightly different shadow edges), and the hands' draws into it count as `FP_OTHER`, not `FP_MASK`, so `LB_FP_SKIP=mask` matches nothing and `late` or `colour` also skip them. With `LB_STEREO_MULTIVIEW=1` the game's own depth reads see a stale right eye unless the DXVK build has twcclegg/dxvk-native#14 (draft), and the start-up line warns; drop that warning and this note when the dxvk pin includes #14. |
| `LB_DEPTH_COPY_FB=1` | DXVK | Every depth copy into an R32F target through `dxvk_copy_depth_to_float` (today `LB_DEPTH_COPY`'s) is done with one full-screen draw per layer instead of through a buffer. On the M5 in stereo the depth pass class went from about 0.43 to 0.20 ms of GPU (measured with dxvk-native#13's `LB_RP_UPLOAD=1` and `LB_RP_SHADOW_DS=1` also on); per-eye shots match the buffer copy's within run-to-run differences. Used only where the device can choose the layer in the vertex shader (`VK_EXT_shader_viewport_index_layer`), the target can be rendered to (colour-attachment usage), and the layers fit `maxFramebufferLayers`; else the buffer copy runs. DXVK's info log (stderr and the DXVK log, `info:` prefix, hidden at `DXVK_LOG_LEVEL=warn` and above) gets one line per outcome the first time it happens: `LB_DEPTH_COPY_FB: depth copied with a shader draw`, or `LB_DEPTH_COPY_FB: buffer copy (<reason>)` naming the condition that failed. Default off (twcclegg/dxvk-native#15). |
| `LB_PIPE_LOG=1` | DXVK | One stderr line per graphics pipeline compiled: `pipe compiled at draw: <ms> ms (lock wait <ms> ms)` (a draw waited for it on DXVK's command thread; the time includes waiting for the shader set's lock, held by a compiler thread, and that wait is also given on its own) or `pipe compiled ahead: <ms> ms` (a state-cache worker compiled it in advance). The lines land among the frame-time lines of their frame, so long frames can be matched to compiles. An at-draw line ends with why the state cache didn't have it: `cache: none (vs in <n>, fs in <n> entries; …)` (no entry with these shaders), `cache: differs of <n> [<fields>] (…)` (entries with the same shaders, the closest differing in the named state; spec constants as `sc<i> <old>-><new>`), or `cache: exact of <n> (…)` (an identical entry not compiled yet). The parenthesis ends with `shaders <ms> ms` (since the youngest of the pipeline's shaders was created; `shaders unregistered` when one of them was never registered with the state cache), `queue <n>` (pipelines waiting for the cache's compiler threads) and `busy <n>`. With the state cache off the line ends with `cache: off`. A draw that waited 1 ms or more for the shader set's lock also logs `pipe lock wait at draw: <ms> ms, found|compiling`; `found` means a compiler thread had just compiled the very state the draw needed, so no at-draw line follows. |
| `LB_SEED=0` | native (iPad, visionOS) | Seed caches: at launch, before the renderer starts, every `*.dxvk-cache` (DXVK state cache, v8 or later) and `*.dxso-cache` (bytecode cache) in the app's `Documents/SkyrimNative/seed/` is merged into the saves folder's own `<executable>.dxvk-cache` / `.dxso-cache`. Only entries it doesn't have yet are appended, each checked against its SHA-1, and only between files of the same format version. A cut-off last entry in the saves folder's file (an interrupted write) is dropped. So a cache recorded elsewhere in the same configuration (for example on a Mac, in the headset's stereo settings) compiles its pipelines during the first launch's loading, not at draw time. Logs `native: seed: <n> of <m> entries from <seed> added to <cache> (now <k>)`, or why a file was skipped. Default: on whenever the folder has such files; `LB_SEED=0` skips it. The seed files hold game-derived data: keep them private (never in a repository). |
| `LB_RP_UPLOAD=1` | DXVK | Any mode, not only stereo. An upload of a buffer with a CPU copy (MANAGED, SYSTEMMEM, and DEFAULT without DYNAMIC or WRITEONLY) no longer ends the render pass. The buffer is copied whole from its CPU copy into a temporary buffer and, while a pass is open, from there into the real buffer in DXVK's init command buffer; a buffer that recorded or in-flight commands use gets a new backing slice first. Buffers the GPU wrote, and buffers over `LB_RP_UPLOAD_MAX` bytes, upload as before. `LB_RP_UPLOAD_MAX` takes bytes or a K or M suffix; the default and the maximum are 1048576 (1M), and 0 turns the switch off. Logs `LB_RP_UPLOAD: snapshot uploads for buffers of up to <n> bytes`. Each upload copies the whole buffer, however little changed, on the game's thread and on the GPU. Costs DXVK memory: in a long boss fight with both `LB_RP_` switches, about 40–55 MB more in use, flat; allocation grows in 128 MB chunks, so it can differ by a chunk either way (twcclegg/dxvk-native#13). |
| `LB_RP_SHADOW_DS=1` | DXVK | With `LB_STEREO_MULTIVIEW=1`: a pass whose one-layer render targets are not larger than the bound two-layer depth-stencil in either dimension, and not the same size, draws with a private one-layer depth-stencil of their size, so it no longer loads and stores the scene's two-layer depth. The back buffer never gets it. Besides the shadow maps this catches any such pass, whether it tests depth or not: in Skyrim the cube map faces, the water reflection near rivers and a 256×256 quad at level loads. Depth drawn in such a pass is not kept in the scene's depth-stencil, and its depth clears don't reach the scene's depth-stencil either. The private surface is shared by every pass of that size and starts undefined, so a pass keeps it only after clearing depth and stencil over the whole target; a depth- or stencil-tested draw or a partial clear before that sends the pass back to the scene's depth-stencil, and the first time it happens logs `LB_RP_SHADOW_DS: … that binding uses the scene depth-stencil (logged once)`. `ResolveZ` and the depth-to-float copy still read the scene's depth-stencil (twcclegg/dxvk-native#13, Limits). |
| `LB_PIPE_LOG=2` | DXVK | Everything `LB_PIPE_LOG=1` logs, plus a second line after each at-draw line: `pipe miss: key <vs>.<fs>.<state>.<pass> near <key> of <n> exact|dc-only|real [<fields>]; write queued|skipped; instances <n>` (or `near none (vs in <n>, fs in <n> entries)`). Keys are hash prefixes of the shaders, the state vector and the render pass format, the same in every launch of the same build and `DXVK_PIPELINE_NORMALIZE` setting, so a key compiled at draw in one launch can be looked for in the next. They don't match across normalization on and off: `near` keys come from the normalized form of the file entry, so they differ from the `pipe cache wrote` key that a build without normalization logged for that entry. `near` is the closest entry read from the state cache with the same shaders; `<fields>` lists every field that differs from it as `name old->new` (values in hex, for example VkFormats as `rt0Fmt 2c->25`), with `dc` after fields that cannot change the pipeline (what `DXVK_PIPELINE_NORMALIZE` clears); `dc-only` means only such fields differ. Also logs `pipe cache wrote: <key>` for each entry written to the cache file, `pipe cache drained: …, <ms> ms after start` when the last of the cache's compiler threads finds the queue empty (among the frame lines, so it shows whether the replay finished before play), `dxso shader new this run: vs|ps <hash>, <n> bytes` for shaders no earlier launch created (only while the bytecode cache is on, so `DXVK_SHADER_BYTECODE_CACHE=0` gives none), and `ff shader created: vs|fs <hash>` for fixed-function shaders. |
| `DXVK_PIPELINE_NORMALIZE=0` | DXVK | Turns off pipeline state normalization. By default DXVK clears the pipeline state that Vulkan ignores before it looks a pipeline up, compiles it or writes it to the state cache: blend state of colour attachments the fragment shader doesn't write or the pass doesn't have, the swizzle of outputs the fragment shader doesn't write, blend factors and ops with blending off, depth state without a depth attachment, depth compare and write with the depth test off, stencil ops with the stencil test off, and the logic op with logic ops off. Draws and cache entries that differed only there (D3D9 sets one blend state for all four render targets, so changing it also changes the three a shader doesn't write) then share one pipeline. Entries written without it are normalized when they are replayed. The context takes the pipeline's dynamic states (blend constants, depth bounds, stencil reference) from the normalized state, so it never sets state the pipeline holds as static. |
| `DXVK_SHADER_BYTECODE_CACHE=0` | DXVK | Turns off the shader bytecode cache. By default DXVK keeps the bytecode of every shader the game creates in `<exe>.dxso-cache` next to the state cache (the saves folder) and creates those shaders on a background thread right after the device on the next launch, so the state cache compiles their pipelines during the menus and loading instead of at the first draw (the game creates most shaders just before it uses them). Every shader any earlier launch created is created, so the compiler threads compile every pipeline in the state cache file on every launch, not only what the session uses, and neither file is ever pruned: the startup work and the memory for compiled pipelines grow with play history. Logs `D3D9: Bytecode cache: creating <n> shaders of earlier runs`, `… created <n> shaders in <ms> ms` and, once the compiler threads go idle, `… state cache compiler threads idle <ms> ms after shader creation started, <n> graphics pipelines compiled meanwhile` (the count includes pipelines compiled at draw in that time) in the DXVK log. A damaged or truncated file is rewritten, keeping the shaders before the damage. The file holds the game's own shader code: keep it out of git (`.gitignore` covers `*.dxso-cache` and `*.dxvk-cache`) and out of anything shipped. |

Related: `LB_MAX_FPS` (visionOS default 45: every second 90 Hz refresh; logged as `present pacing: at most 45 fps
(LB_MAX_FPS)`), and `LB_WINDOW` (render size, also written into `SkyrimPrefs.ini`: `prefs: render size WxH (LB_WINDOW)
in <path>`). `LB_FOV` sets the game's field of view at its 4:3 reference; with `LB_EYE_VIEWS=1` and `LB_FOV` unset (or `LB_FOV=eyes`) it follows the eyes instead: the compositor asks for a frustum holding both eyes' whole frusta plus its margin, and the runtime sets the field of view from that and the back buffer's aspect (`eye views: game field of view <deg> degrees (4:3 reference) to cover the eyes: tangents <x> x <y>, back buffer WxH`). A number in `LB_FOV` always wins. The vertical field stays the same at any
aspect, and the horizontal grows with the window's width.
