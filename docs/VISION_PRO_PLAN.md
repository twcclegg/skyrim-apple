# Vision Pro plan

> **Dated snapshot, 2026-11-28.** Status and work list are as of that day's merge round (what it merged and
> what it left open is under [Status](#status-2026-11-28)) and the issue #42 thread. The only headset results
> since 19 Nov are the timings and logs of an unattended session on 28 Nov ([#42-c47], [#42-c48]). Nobody wore
> the headset then, so every judgement of the picture or of comfort on the headset is from 19 Nov or earlier.
> Other results since 19 Nov are from Macs.

Native Apple Vision Pro support for the AOT-recompiled 2011 Skyrim runtime, developed in
`twcclegg/skyrim-apple` (DXVK in `twcclegg/dxvk-native`, branch `skyrim-apple`). Upstream
(`zschwendi/skyrim-apple`) is inactive. This document says what the project is now and what comes next, in
order. Measurements and their history are in [perf/LOG.md](perf/LOG.md) and issue #42. Rewritten 2026-11-20,
refreshed 2026-11-28; the earlier milestone plan is summarised under [Superseded](#superseded). The project's
one rule is in [AGENTS.md](../AGENTS.md).

## Status (2026-11-28)

- **Target:** the game at 45 fps on the 90 Hz display, each game frame shown for two refreshes: **22.2 ms per
  game frame** for CPU, GPU and the compositor's share.
- **Works on the M2 Vision Pro:** live per-eye stereo (DXVK multiview), head tracking, and the
  depth-reprojecting immersive compositor, at the full field of view of both eyes. In Riverwood the game holds
  45 fps and every refresh is presented (headset, 19 Nov; [#42-c37]). It held 45 fps there again on 28 Nov with
  eye views on (p95 22.3 ms, unattended; [#42-c47]).
- **Combat does not hold 45 fps yet, and there is no clean combat figure.** The first stereo boss-fight runs on
  the headset are logged ([perf/LOG.md](perf/LOG.md), 28 Nov; [#42-c47], [#42-c48]): three unattended runs at
  1600×1100 with eye views, on a staged build that carried pull requests not merged at the time. Calm 45.0 fps
  in the two runs that report it. Early combat 24.7 / 34.2 / 28.8 fps, with main-thread work of 24.9 / 17.3 /
  22.9 ms mean against the 22.2 ms budget for the whole frame. Every run reached thermal state *serious*, and
  each froze for seconds on pipelines compiled at draw (item 5), so none of them is the budget measurement. The
  three-arm frame-budget session (item 1) has still not been run.
- **Not known:** what combat costs with the headset cool and the caches warm, and whether the limit is then the
  CPU or the GPU.
- **Windowed play** (Shared Space window) also works: about 60 fps at 1280×720, with audio, keyboard and saves.
  The trackpad can't keep the pointer in the window, so mouse look stops at its edge.
- **Visible defects:** freezes and hitches from pipelines compiled at draw time (item 5): up to 6.1 s for one
  frame in the 28 Nov boss fights ([#42-c48]). The reticle doubled on fast pans on 19 Nov; the flat HUD layer
  (#66, #85) is the fix and is on in the device's play preset, not yet looked at on the headset. Eye views broke
  the sun shadows on the headset on 19 Nov; with the per-eye mask (#71, open) they match a per-eye reference
  on the M5, not yet looked at on the headset (item 4).
- **Merged since 20 Nov:** #81 and #82 (the project rule, AGENTS.md), #83 and #84 (comfort: re-entry and Resume,
  comfort INI defaults), #87 (compositor cost switches). Then the 28 Nov round:
  - *Stereo and the interface:* #63 with dxvk-native #6 (mono when the device can't render multiview), #66 with
    dxvk-native #7 (the interface as a flat layer, `LB_HUD_LAYER=1`), #85 (that layer's scale and placement).
  - *GPU and render passes:* #80 with dxvk-native #13 (`LB_RP_UPLOAD`, `LB_RP_SHADOW_DS`), #90 with dxvk-native
    #15 (`LB_DEPTH_COPY_FB`), #89 with dxvk-native #14 (`LB_SKIP_SCENE_DEPTH`, experimental), dxvk-native #17
    (`LB_STEREO_REBUILD`: on that path, the sun-shadow pass's unprojection constants rebuilt per view) and
    dxvk-native #16 (`LB_RP_ENDS`).
  - *Pipelines and caches:* #95 (seed caches: the player's own caches in `Documents/SkyrimNative/seed` on the
    device are merged into the saves folder's at launch), #77 (`tools/cache_overlap.py` compares two state
    caches), #86 (`tools/shader_index.py` indexes the game's shaders by DXVK key).
  - *Measurement and diagnostics:* #68 (per-phase frame budget in `summary.json`, the headset session driver and
    report), #70 (`LB_TAP_SHOT`: each eye as the compositor gets it), #78 (`LB_PASS_STATS`), #88
    (`LB_HIDDEN_DRAWS`), #94 (`LB_D3DTRACE` names each shader set by a hash of its bytecode), #79
    (`boss-fight-clear-mac`, the boss fight without the storm).
  - *Rule and docs:* #93 (AGENTS.md: the scope of the headset rule; nothing derived from the game's files,
    shader and pipeline caches included, is committed or distributed) and this rewrite (#67).
- **Open, held for a headset measurement or a design decision:** #64 (per-pixel depth search by default), #65
  (head steering), #69 with dxvk-native #8 (cached shaders created at startup), #71 with dxvk-native #9 and #72
  (per-eye shadow mask, bloom and distance blur), #73 (stereo read diagnostics), #74 with dxvk-native #10
  (pipeline miss log, state Vulkan ignores normalized), #75 and #76 (stereo placement of an image-space quad
  and of the screen blood), dxvk-native #11 (`LB_PIPE_STAGES`) and #12 (`dxvk.drawPipelineCache`). #91
  (`LB_SCISSOR_BOUND`) was closed unmerged (item 8).
- **What has run on the headset since 19 Nov:** only the 28 Nov session's staged build: that morning's main
  (with #83, #84 and #87) plus #66, #85, #69, #74, #71, #72, #75 and #76 as they then stood, with dxvk-native
  #7 to #11 (the session's run sheet, `docs/handoff/fresh-eyes-1-session.md` on branch `headset/fresh-eyes-1`).
  Its log shows #84's comfort defaults applied, and it timed #87's switches (item 2). Nobody has looked at any
  of it, #83's way back into the space was not exercised, and the round's other device-side changes were not
  in that build.

## How it works

### Runtime (from the iPad port)

- `gen/` (private, per user) is the x86 game lifted to C and compiled for arm64 with the runtime, with pinned
  guest registers (`LB_PINNED_REGS`, which also needs three LLVM passes off: `macos/CMakeLists.txt`).
- `runtime/` emulates Win32, D3D9, XAudio and DInput. D3D9 goes through `runtime/d3d9_bridge*.cpp` into DXVK
  (D3D9 → Vulkan) → MoltenVK → Metal.
- `runtime/platform_sdl.c` owns the SDL2 window, event pump, pacing and suspend; `ipad/native_bridge.mm` is the
  C API the SwiftUI launcher calls. The game runs on the main thread inside the launcher.
- `ipad/build.py --platform visionos` builds one static `libSkyrimNative.a` (gen, runtime, SDL with the
  visionOS overlay, DXVK, MoltenVK, FFmpeg) that `xcodebuild` links into the `SkyrimVision` app. The 4 GiB guest
  reservation uses `extended-virtual-addressing` and `increased-memory-limit`.

### Stereo: DXVK multiview

- `LB_STEREO_MULTIVIEW=1` gives two layers to colour targets of the back buffer's size and to their
  depth-stencil, and draws those passes once with two views (main scene, effects, first person, full-size post,
  interface). Each view gets its own clip matrices. Shadow maps, the downsampled post chain and the sun-shadow
  mask pass (`refl` class, renamed `mask` in #71; the back buffer × `iShadowMaskQuarter`/4, so 960×540 at
  1280×720 and 1200×825 at 1600×1100 with the low preset's 3; see [perf/LOG.md, Pass classes](perf/LOG.md#pass-classes))
  stay mono, and the two-view passes sample them in both eyes.
- `LB_STEREO_EYE_UNITS=2.24` (half of a 64 mm separation at 70 units per metre) is required; without it live
  stereo stays off.
- `LB_DEPTH_COPY` (on with multiview) replaces the game's second scene pass into an R32F depth target with a GPU
  copy of the hardware depth: −12% GPU in stereo on the M1. `LB_DEPTH_COPY_FB=1` (#90 with dxvk-native #15, off
  by default) makes that copy with a shader draw instead of through a buffer.
- `LB_SKIP_SCENE_DEPTH=1` (#89 with dxvk-native #14; experimental, off by default, not for the headset yet)
  makes the game resolve its own depth buffer instead, so the lifted code skips that pass as well as its draws.
  On that path the sun shadows come from one full-screen quad that rebuilds each pixel's position from depth
  with the game's single camera, which is wrong for each eye. dxvk-native #17 (`LB_STEREO_REBUILD`, on by
  default with multiview) rebuilds that pass's unprojection constants per view ([#92-c3], [#92-c5]; the M5
  only).
- `LB_STEREO_PRESENT=1` hands both eyes' final pictures and depth layers to the compositor through the present
  tap in `d3d9_swapchain.cpp` (`VK_EXT_metal_objects`). The interface is drawn in the scene at 2 m
  (`LB_STEREO_HUD_DEPTH=2`) or, with `LB_HUD_LAYER=1` (#66 with dxvk-native #7), as its own flat layer, which
  #85 scales and places.
- First-person draws write depth through their own near plane; the bridge rescales it to the world's
  (`LB_FP_DEPTH_SCALE`), so hands and weapons are reprojected at the right distance.
- On a device without layered rendering (the visionOS simulator) #63 with dxvk-native #6 falls back to mono.

### Immersive compositor (`apple/Sources/App/ImmersiveScreen.swift`)

- A `CompositorLayer` frame loop at 90 Hz shows the newest finished game frame; at 45 fps each is held for two
  refreshes (`immersive cadence: … held 2`). With `LB_FRAME_REPEAT=1` (#87) the compositor itself runs at 45 Hz,
  each of its frames shown for two refreshes, which halves its cost per game frame; the pose it corrects to is
  then up to 22 ms old instead of 11.
- Each eye's picture is drawn as a mesh from its depth layer, at the pose it was rendered with, and viewed from
  the current head pose, so head motion between game frames is corrected with parallax. `LB_IMMERSIVE_REFINE=N`
  adds a per-pixel depth search that removes the mesh's shards at foliage edges (#64 makes it the default).
- Gaps the mesh leaves at depth edges get a blurred fill (`LB_IMMERSIVE_HOLES`, on by default; about 2.3 ms of
  compositor GPU on the headset, 16 Nov).
- Cost on the headset, without #87's switches: 3.4–4.2 ms per refresh, twice per game frame (19 Nov); 3.39 ms
  mean, p95 4.48, on 28 Nov ([#42-c47]).
- Implemented and not in the play preset: system foveation of the compositor pass (`LB_FOVEATION=1`, never
  timed on the headset), following the player between game frames (`LB_IMMERSIVE_MOTION=1`), and #87's cost
  switches (`LB_IMMERSIVE_REFINE_EXIT`, `LB_IMMERSIVE_SEED`, `LB_IMMERSIVE_GRID`, `LB_FRAME_REPEAT`, with
  `LB_IMMERSIVE_PASS_TIME` to time them; [perf/IMMERSIVE_OPTIONS.md](perf/IMMERSIVE_OPTIONS.md#compositor-cost-switches)).
  Movement following and #87's switches were timed on the headset on 28 Nov with nobody looking (item 2).

### Head steering (`LB_IMMERSIVE_HEAD=1`, [HEAD_TRACKING.md](HEAD_TRACKING.md))

The compositor publishes the head's yaw and pitch; each game frame the runtime turns the game's camera toward
them with synthetic mouse look, closed-loop on the camera it reads at Present. Aim follows the head; the right
stick adds a body yaw offset. The compositor corrects what steering hasn't caught up with. On the headset,
steering trailed by up to 12.5° in pitch and its vertical-inversion detector flipped; #65 fixes both (Mac
sweep: lag 5.4°/8.8° → 2.2°/3.8° mean/max).

### Field of view and eye views

- Each eye sees tangents 1.732 outward, 1.0 inward, 1.0 up, 1.192 down, eyes 66 mm apart (about 105° × 95°).
  A symmetric game frustum covering both eyes plus the compositor's 2° margin is ±1.881 × ±1.280: `LB_FOV=119.8`
  at the 4:3 reference. Per eye only about 62% of the rendered pixels are ever shown.
- With eye views on, the game's field of view follows the eyes (#61): 119.8° with the measured tangents, and
  `LB_FOV` stays unset. With eye views off, and in mono, `LB_FOV` must be set by number: left unset it stays at
  the game's 65, the field of view of the 18 Nov launch check, where each eye saw a small window floating in
  black.
- Eye views (`LB_EYE_VIEWS=1`, with `LB_EYE_LATE=1` turning the eyes toward the head before the main pass)
  render each layer through that eye's own frustum. On the headset on 19 Nov they put the scene's shadows on a
  tilted plane in one eye and made them swim in the other, and they were turned off. Found since: the
  sun-shadow mask was drawn once, with the left eye's camera (item 3). #71 with dxvk-native #9 draws it per eye
  and #72 does the same for the bloom and distance-blur targets; both are open (item 4).
- **Where eye views stand (28 Nov):** on, with late eyes, in the device's play preset and in the stereo arms of
  the budget session (item 1). The build on the headset is a staged one that carries #71 and #72. With #71 the
  default path's sun shadows match a per-eye reference within noise in both eyes on the M5 ([#92-c5]):
  **measured on the Mac, not yet looked at on the headset.** The 28 Nov session ran with eye views, but nobody
  wore the headset, and its per-eye shadow check is still to do ([#42-c47]). Main does not have #71: there the
  mask is still drawn once, the state in which eye views broke the shadows on 19 Nov.

## Current best headset config

Two configs matter, and they differ in eye views: what the headset runs now, and the last one a wearer judged.

| Key | Play preset on the device (28 Nov) | Last config a wearer judged (19 Nov) |
|---|---|---|
| `LB_IMMERSIVE_HEAD` | `1` | `1` |
| `LB_STEREO_EYE_UNITS` | `2.24` | `2.24` |
| `LB_STEREO_MULTIVIEW` | `1` (turns on `LB_DEPTH_COPY`) | `1` (the same) |
| `LB_STEREO_PRESENT` | `1` | `1` |
| `LB_EYE_VIEWS`, `LB_EYE_LATE` | `1`, `1` | off |
| `LB_FOV` | unset: with eye views the field of view follows the eyes | `119.8` |
| `LB_WINDOW` | `1600x1100` (1.45, close to the 1.47 aspect of the frustum that covers both eyes) | `1600x1100` |
| Interface | `LB_HUD_LAYER=1`: its own flat layer | `LB_STEREO_HUD_DEPTH=2`: in the scene at 2 m |
| `LB_IMMERSIVE_REFINE` | `4` | `4` |
| `LB_MAX_FPS` | `45` (the visionOS default) | `45` |

The preset's keys are as the run sheet for the next worn session lists them
(`docs/handoff/fresh-eyes-2-session.md` on branch `headset/fresh-eyes-1`). It runs on the staged build named
under Status, which has the per-eye shadow fixes (#71, #72) that main does not. On a build from main alone, eye
views still draw the shadow mask once (the 19 Nov fault), so the 19 Nov column is the only one whose picture a
wearer has seen.

Riverwood at the 19 Nov config (capped; [perf/LOG.md](perf/LOG.md), 19 Nov): DXVK GPU busy 57–65%,
12.7–14.4 ms per frame; game GPU latency mean 15.2 ms; compositor 3.4–4.2 ms per refresh. Capped busy time on
Apple GPUs is not a cost measure (the GPU clocks down with slack; #42 correction), so the headroom is uncertain
both ways. Riverwood at the preset's settings plus logging keys (28 Nov, unattended; [#42-c47]): 45 fps idle and
running, p95 22.3 ms; compositor 3.39 ms per refresh. Measured wins not yet in either, each waiting for a
headset pair:
- `LB_LOCK_STAGING=1`: −3 to −10% game work by phase on the M5, but Whiterun pan p95 +5.3% even with
  cool-downs ([#42-c26]).
- #80's render-pass switches (`LB_RP_UPLOAD=1 LB_RP_SHADOW_DS=1`, with dxvk-native #13): about −0.4 ms of GPU
  per frame in Riverwood and −0.6 to −0.8 ms in the boss fight, uncapped on the M5 (item 6).

## Work list, in order

Item numbers are fixed labels from the 2026-11-20 rewrite (the log and pull requests cite them as "plan item N");
the rank is by expected value per effort. S ≤ 1 day, M 2–4 days, L a week or more.

| Rank | Item | What | Size / where | Depends on |
|---|---|---|---|---|
| 1 | 1. Headset frame budget | **Still not run.** The session is `tools/bench/sessions/budget.json` (#68; `tools/bench/session.py` drives it and `report.py` writes its tables). Three arms: stereo 1600×1100 and stereo 1280×880, both with `LB_EYE_VIEWS=1 LB_EYE_LATE=1` and no `LB_FOV`, so the field of view follows the eyes (119.8° with the measured tangents); and mono 1280×880 with `LB_FOV=119.8` and `LB_DEPTH_COPY=1`. The stereo arms draw the interface in the scene (`LB_STEREO_HUD_DEPTH=2`), not as the play preset's flat layer. **The mono arm matches the stereo field of view by number only:** it has no eye views, so nothing but that number ties it to the eyes. Two warm-ups, then the arms interleaved for two rounds in `boss-fight-avp` and `whiterun-market-avp`; then one uncapped stereo 1600×1100 boss fight (on the headset that is `LB_MAX_FPS=0` only; see [Validation conventions](#validation-conventions)). The stereo arms need #71 and #72 in the build for right shadows (item 4). What exists instead: three unattended stereo boss fights on 28 Nov (Status; log), each at thermal *serious* by its end and frozen by at-draw compiles. The third still froze for 6.1 s, so the session's two warm-ups may not fill the stereo cache (item 5), and each run needs a cool start. Decides GPU work vs CPU work next, and whether 1600×1100 holds in combat | S / headset | — |
| 2 | 2. Compositor cost | **Timed on the headset 28 Nov, not yet looked at** (unattended, standing in Riverwood, `LB_IMMERSIVE_PASS_TIME=1`; compositor GPU per refresh, mean (p95); [#42-c47], [#42-c48]). Base (`LB_IMMERSIVE_REFINE=4`): 3.39 (4.48) ms, 90 Hz presented. `LB_IMMERSIVE_REFINE=2` with `LB_IMMERSIVE_REFINE_EXIT=0.25` and `LB_IMMERSIVE_SEED=1`: 3.22 (3.71), but the layer presented at 45 Hz, steadily in a 2-minute repeat (unexplained). Those plus `LB_IMMERSIVE_GRID=161x91`: 2.35 (3.20) at 90 Hz. Plus `LB_FRAME_REPEAT=1` instead: 3.17 (3.69), each frame shown for 2 refreshes (halves the compositor's cost per game frame; judge the older pose). Plus `LB_IMMERSIVE_MOTION=1` instead, walking: 2.71 (3.70) at 90 Hz. The game held 45 fps in every arm. Left to do: a wearer's look at each arm (the coarse grid fails the reference tolerance in #87, so foliage has to look the same), the cause of the 45 Hz presentation, and `LB_FOVEATION=1`, not timed. Then make the clean ones the default | S / headset, worn | #64 |
| 3 | 3. The mask pass | **Done 2026-11-20:** the `refl` pass is the deferred sun-shadow mask (back buffer × `iShadowMaskQuarter`/4), drawn mono with view 0's matrices and before the late eye turn. With the measured eye tangents the right eye's ground shadow error is 17.0 against 2.2 for plain multiview (M1, 0–255 scale). The mask draws geometry; it does not rebuild position from depth | S / Mac | — |
| 4 | 5. Pipelines compiled at draw | **The cause of the multi-second freezes in combat on the headset** (28 Nov, [#42-c48]): in one stereo boss fight 62 pipelines compiled at draw within four frames took 10.9 s, in the next 39 took 6.6 s at an earlier point. They are stereo variants met for the first time: nearly all differ from their nearest cached entry in the view mask (0 → 3) and in bits of spec constant 12. A run that has recorded them does not freeze there again (the same frames peak at 50 ms), so the cache converges run by run (inferred there). At-draw compiles per boss fight: 404 (43.0 s) on a cold cache, then 109 (15.6 s) and 130 (8.5 s). The warm-launch check passed in Riverwood: 200 at draw on the first launch, 12 on the relaunch, with 608 cached shaders created in 91 ms, so compiled shaders survive a relaunch on the headset ([#42-c47]; that build had #69 and #74). Earlier, a warm state cache still compiled at draw in stereo (19 Nov headset play session: 160 compiles, longest 201 ms; log). Merged 28 Nov: #95, seed caches. At launch the app merges the cache files in `Documents/SkyrimNative/seed` into its own, so a cache the player recorded in the headset's stereo settings compiles its pipelines during loading instead of at draw; checked on test files, not yet in a launch with a seed in place. Such a cache is derived from the game: it is recorded from the player's own copy, moved only by the player between their own devices, and never committed or distributed (AGENTS.md, #93). #77 and #86 are its tools (comparing two caches; indexing the game's shaders from the player's own files). Open: #69 with dxvk-native #8 creates cached shaders at startup, so warm launches compile 4–15× fewer pipelines at draw (M5, log 21 Nov); #74 with dxvk-native #10 logs misses field by field and normalizes state Vulkan ignores (warm at-draw compiles 225 → 192, M1); dxvk-native #11 (`LB_PIPE_STAGES`) splits the stages: on the M1, 88% of a compile over 100 ms is MSL → `MTLLibrary`, and with the OS's Metal cache warm known pipelines recompile in 1.2 ms median; dxvk-native #12 (`dxvk.drawPipelineCache`) helps only if visionOS drops that cache (M1, cache empty: at-draw total 35.9 → 19.2 s). Pipe logs on 27 Nov (M1, [#42-c38], [#42-c40]): cold, 99.4% of compile time is inside the Vulkan pipeline creation call; warm, 28 of 73 misses differ from a cached entry in a few fields (cull mode alone in 11), and dynamic cull mode, depth write and stencil would make about 16 of the 73 hits (inferred). Next: how fast a seed cache recorded in the headset's config converges (reported as started in [#42-c48]; no result yet), then the boss fight on the headset with it; then dynamic state | M / headset, then Mac | — |
| 5 | 9. Comfort session | One worn headset session for #65 (steering), the flat HUD layer (#66 with dxvk-native #7, and #85's scale and placement: merged, off unless `LB_HUD_LAYER=1`, on in the device's preset), and `LB_IMMERSIVE_MOTION=1` against 0 while moving; merge what passes of the open ones. Check #83 (a way back into the space, a visible Resume) and #84 (comfort INI defaults: no kill-cam, idle orbit or radial blur) in the same session. None of this has been looked at yet: the 28 Nov session was unattended ([#42-c47]) | S / headset, worn | #64 |
| 6 | 10. CPU wins onto the headset | (a) `LB_LOCK_STAGING=1` by default after one headset pair, watching Whiterun pan p95 ([#42-c26]); (b) **measured 2026-11-21:** the three LLVM passes pinned registers turn off cost 0.3–0.5% of game work (Riverwood, the M5), so a compiler fix is not worth carrying for speed; (c) `LB_STRICT_TRAP` only if the CPU binds. It exists only on the unmerged branch `perf/strict-trap`, not on main | S / headset, M5 | (a) rides with 1 |
| 7 | 6. GPU attribution | **Measured (the M5).** 21 Nov (log): GPU 6.7 ms per frame in Riverwood, 9.1–9.8 in the boss fight; main scene 2.7–3.4, effects 1.3–2.4, shadows 0.9–2.3 (both grow in combat), depth pass 0.45; `bFloatPointRenderTarget=0` and `d3d9.floatEmulation` save nothing. The pass splits now have fixes ([#42-c44], [#42-c46]): #80 with dxvk-native #13 (`LB_RP_UPLOAD`, `LB_RP_SHADOW_DS`), both together −0.39/−0.38 ms in Riverwood and −0.81/−0.62 ms in the boss fight (uncapped, eye views, 8 rounds; the boss spread is wide), boss-fight passes per frame 82 → 27; dxvk-native #16 (`LB_RP_ENDS`) finds under one same-target split per frame left with both; dxvk-native #15 with #90 (`LB_DEPTH_COPY_FB`) takes the depth class from 0.43 to 0.20 ms. A candidate headset stack, both #80 switches + `Imagespace:bDoDepthOfField=0` + `Display:fShadowDistance=1000`, saves 1.15 ms in Riverwood and 1.5–2.3 ms (about 20%) in the boss fight; its two INI keys change the picture. Capped at 45, neither the #80 switches nor the stack changes Mac frame time. Combat GPU time is 23–31% pixel-bound (39–41% calm, [#42-c45]); the storm costs nothing measurable (#79, [#42-c46]). All of these merged on 28 Nov, the switches off by default, as did the diagnostics #78 (`LB_PASS_STATS`), #88 (`LB_HIDDEN_DRAWS`) and #94 (`LB_D3DTRACE` names each shader set by a hash of its bytecode, so a trace says which of the game's shaders a pass uses). Also merged, experimental and off: #89 with dxvk-native #14 (`LB_SKIP_SCENE_DEPTH`), not for the headset yet because the hands' and weapon's depth is missing from the compositor's depth; in stereo it needs dxvk-native #17 for its sun shadows ([#92-c3]). Next: the #80 and stack arms on the headset with item 1 | S / headset | — |
| 8 | 4. Per-eye shadow mask, earlier late eyes | **Draft #71 with dxvk-native #9 (2026-11-20):** right-eye error 17.0 → 3.3 on the M1, about +0.45 ms per frame there. The remaining 3.3 was the bloom and distance-blur targets (quarter size, drawn mono): draft #72 draws them per eye, bringing the right eye to run-to-run noise for about +0.3 ms. On the M5 the two cost 0.4–0.6 ms of GPU uncapped and nothing in frame time capped at 45 (log 21 Nov). Drafts #75 (an image-space quad over the final image is post) and #76 (the screen blood placed as the interface) fix two more stereo placements; #73 adds the diagnostics that found #72's targets. On the M5 with eye views, #71's shadows match a per-eye reference (the mask at back-buffer size) within noise in both eyes; without eye views the one-layer mask leaves the right eye 12.0–13.7% of pixels off against 6.2–11.3% in the left (run-to-run noise 3.9–9.3%; [#92-c4], [#92-c5]; log 28 Nov). So with #71, `iShadowMaskQuarter=4` is not needed on the headset; on a build without #71 it is still the zero-code check (it makes the mask back-buffer-sized and so two-view). All of these are open and await the headset check. The staged build on the headset has #71, #72, #75 and #76 and ran with eye views on 28 Nov, but unattended: the per-eye shadow look (sunlit leaf shadows, one eye closed, then the other) is still to do ([#42-c47]). Makes eye views usable, so each eye uses all its pixels | L / headset | 3 (done); 7 for device captures |
| 9 | 7. Right-eye captures on the device | `LB_SHOT` returns layer 0 for both eyes on the headset. #70 (`LB_TAP_SHOT`, merged 28 Nov) captures each eye from what the compositor is handed; the Mac build passes, the device check is to do | S / headset | — |
| 10 | 11. Budget report in the repo | #68 (merged 28 Nov): a per-phase `budget` in `summary.json` (cadence, GPU busy and latency, compositor GPU, at-draw compiles, hitches, thermal state), the session driver `session.py` and `report.py` in `tools/bench`, and the budget session as `sessions/budget.json`. That session has not been run with it yet (item 1) | S / headset | — |
| 11 | 12. Plan and log | This document and the repaired log (#67). The `refl` label is settled (log, Pass classes); #71 renames the class `mask` | S | — |
| 12 | 13. Soak | 30 min of scripted Whiterun at the chosen config, on AC then battery | S / headset | 1 (ideally 2, 5) |
| 13 | 8. Skip unseen pixels | **Closed 2026-11-28, not built.** The idea: near depth in the part of each eye's picture that eye never shows, per view, so early depth rejects it there. #91 (`LB_SCISSOR_BOUND`, closed unmerged; its branch is kept) bounded the saving from above with a scissor (the M5, boss fight, uncapped, 6 rounds; GPU per frame, calm / early / late). Without eye views a 45% cut saved 13.0 / 17.9 / 12.4%, above the 8% bar ([#91-c1]). But eye views already drop what lies outside each eye's rectangle: on top of eye views and both #80 switches, the 21.5% cut left to a mask (about the lens corners outside an inscribed ellipse) saved 5.4 / 3.7 / 6.1% (0.34 / 0.28 / 0.50 ms, the combat sd as large as the mean), and a real mask would save less than a scissor. Verdict there: not worth building on top of eye views ([#91-c2]). The first figure matters again only if eye views are given up, that is if item 4 fails on the headset (inferred) | M / M5 | — |
| 14 | 14. Alternate-eye compositor | Only if 1 shows the GPU binding in combat: show `LB_STEREO_ALTERNATE=1` frames (rendering is on main, #52) by keeping one frame slot per eye and moving each from its own render time, rays from each eye's origin. Near-zero extra GPU and no mono-pass shadow fault; each eye updates at half the game rate and the eyes are one frame apart, so self-moving objects may shimmer (comfort to judge on the headset). Was the alternative to 8, now closed | M / headset | 1; after 2 in `ImmersiveScreen.swift` |

**What runs where:** the headset is the bottleneck. The 28 Nov unattended session took 2's timings and 5's
warm-relaunch count. A worn session comes next: 2's looks, 9 and 4's shadow check (its run sheet is
`docs/handoff/fresh-eyes-2-session.md` on branch `headset/fresh-eyes-1`). The budget session (1, with 6's arms
and 10a) covers the rest of the timing; its runs can go unattended as the 28 Nov runs did, but its two
questions about the picture need a wearer. 7's device check fits either session; 13 runs unattended afterwards.
On the Macs meanwhile: 5's seed-cache work and 12 (this document). Serial: #64 → 2 in `ImmersiveScreen.swift`,
where #66 has landed; 4 (#71, #72) edits `d3d9_bridge.cpp` on top of the merged #63, #66 and #70.

**Not on the list, with reasons**
- More lifter work (#22 items 2–5, #57 stack slots, PGO, order file): each measured as nothing on top of pinned
  registers. Reopen only if item 1 shows game work p95 over about 18 ms at FOV 119.8.
- Havok threading, guest CPU count, QoS hints, half-rate shadows, single-threaded device: closed with numbers
  (#42).
- Foveated game render through a MoltenVK rate map: it broke the same screen-position shadow lookups (#21), and
  the rate map saved no measurable GPU time at 0.43 of the pixels (mono 1600×1100, the M5, 27 Nov,
  [#42-c45]). Closed.
- Temporal upscaling: MetalFX's temporal scaler is unavailable in the visionOS SDK, and neither it nor a
  hand-written resolve gained in moving foliage (#21).

## Constraints

- **The game runs only on the headset** (its CPU, GPU and memory); other machines are build, test and
  measurement hosts. See [AGENTS.md](../AGENTS.md).
- **Nothing derived from the game's files is committed or distributed** (#93): generated code, shaders, shader
  and pipeline caches, screenshots. Each is built locally from the player's own copy. A seed cache (item 5) is
  the player's own, recorded on their device or copied by them between their own devices; the app never ships
  one.
- **Hardware:** the original M2 Vision Pro (8-core CPU with 4 performance cores, 10-core GPU, 16 GB),
  visionOS 27.3. The M5 MacBook Air is the A/B machine for GPU and CPU questions; the 8 GB M1 swaps and is used
  for counts, captures and builds.
- **Thermals and power:** after about 2 h on battery, runs were 7% slower at the same thermal state, then reached
  *serious* ([#42-c4]). Drop runs at *serious* from comparisons. On 28 Nov, on wall power and not worn, each
  stereo boss-fight run that started at nominal after a 5-minute cool-down was at *serious* by its end
  ([#42-c47], [#42-c48]).
- **Memory:** a one-hour stereo soak on the M5 held the process at 980–1,137 MB resident with no growth
  ([#42-c22]); no headset memory figure is in the log yet.

## Validation conventions

- Label every claim measured / read / inferred; a Mac or the simulator is not the headset.
- Per run: device, OS, build and DXVK commits, thermal state, frame counts, logs.
- **Measure GPU cost uncapped:** `LB_MAX_FPS=0`, and `d3d9.presentInterval = 0` in the file `DXVK_CONFIG_FILE`
  names. On a Mac the bench points `DXVK_CONFIG_FILE` at `macos/runtime.conf`, which has no `presentInterval`,
  so add it there or to a copy. On the headset `ipad/native_bridge.mm` rewrites `Saves/dxvk.conf` at every
  launch and sets `DXVK_CONFIG_FILE` to it, so `presentInterval` can't be set there without a code change (a
  launch-environment hook, or a `dxvk.conf` that isn't overwritten); until then a headset run is uncapped by
  `LB_MAX_FPS=0` alone. Capped busy time misstates differences because Apple GPUs clock down with slack.
- Interleave arms, rotate the order, one warm-up per arm, six or more rounds for the boss fight; pin the weather.
- On a Mac the OS's Metal cache hides compile time: count compiles there, time them on the headset.
- `LB_SHOT`'s per-layer capture is wrong on the device (item 7); verify stereo by capture on a Mac.
- `LB_*` switches with an A/B for each risky setting. Never commit `gen/`, game files, shader or pipeline
  caches, provisioning, team or bundle IDs, or captures of the game.

## Superseded

The 2026-11-10 plan had milestones M0 (bring-up), M1 (windowed play), M2 (a mono "cinema" screen in the
immersive space), M3 (alternate-eye stereo through hooks on the game's camera, with M3a as the fallback: mono with
the head turning the game camera) and M4 (PSVR2 Sense). Windowed play and the cinema screen were built (the
bring-up blockers: SDL visionOS overlay, xros MoltenVK and FFmpeg, build tooling, memory entitlements, deployment
target, launcher gating). The cinema screen grew into the depth-reprojecting compositor. Alternate-eye stereo and
the camera hooks were replaced by DXVK multiview (both eyes every frame) and by head steering through mouse look,
which needs no regenerated code; M3a became head steering. (Alternate-eye rendering itself survives as
`LB_STEREO_ALTERNATE`, rendered through DXVK's clip shift rather than camera hooks; its compositor side is work
item 14.) PSVR2 Sense input is deferred: no controllers to test with. The full text is in git history.

### Game camera addresses (from the old M3 notes; used by `game_camera_read` in `runtime/d3d9_bridge.cpp`)

Static reads of the 1.9.32.0.8 executable; only the camera read itself is verified at runtime.
- Main world NiCamera W: `*(*(0x1B2E8BC)+0xB8)`. World rotation +0x54..+0x74 (3×3, row-major), translation
  +0x78..+0x80, world → clip matrix +0xA8..+0xE4, frustum tangents l r t b +0xE8..+0xF4, near/far +0xF8/+0xFC,
  ortho +0x100. 0xAB8640 builds the matrix from the transform and the frustum.
- PlayerCamera singleton 0x12E7288: worldFOV +0xAC, firstPersonFOV +0xB0. FOV → frustum at 0xB17960.
- Frame order in 0x69F950: PlayerCamera update (0x73F240) → world render 0x69BDF0 (frustum via 0x6975D0). The
  first-person camera (0x697FC0 / 0x698B30) re-runs 0xB17960 on W with firstPersonFOV and restores W's frustum.

<!-- Issue comments cited above: #42-cN is the Nth comment on issue #42, as in perf/LOG.md; #91-cN and #92-cN
     the same for pull request #91 and issue #92 -->
[#42-c4]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6912103883
[#42-c22]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6941075032
[#42-c26]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6942112816
[#42-c37]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-7027983120
[#42-c38]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-7219905158
[#42-c40]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-7220194302
[#42-c44]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-7225563008
[#42-c45]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-7228572508
[#42-c46]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-7231174154
[#42-c47]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-7244093897
[#42-c48]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-7244265874
[#91-c1]: https://github.com/twcclegg/skyrim-apple/pull/91#issuecomment-7242761624
[#91-c2]: https://github.com/twcclegg/skyrim-apple/pull/91#issuecomment-7243150914
[#92-c3]: https://github.com/twcclegg/skyrim-apple/issues/92#issuecomment-7243806787
[#92-c4]: https://github.com/twcclegg/skyrim-apple/issues/92#issuecomment-7244064405
[#92-c5]: https://github.com/twcclegg/skyrim-apple/issues/92#issuecomment-7244181141
