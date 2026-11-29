# Performance and measurement log

One entry per change or measurement: hypothesis, change, check, before/after numbers, verdict, in date order.
Numbers are from the M1 (MacBook Air, 8 GB) unless marked; later entries also use the M5 (MacBook Air, the A/B
machine) and the M2 Vision Pro ("the headset"). Private inputs (`gen/`, game files, logs, screenshots) stay
outside git.

- From 2026-11-13 on, many results were first posted on issues #21 and #42. Entries that summarise them cite the
  comment: `#42-c11` is the 11th comment on #42 (linked at the end of this file). Dates are the local date of the
  work. The 28 Nov entries cite pull request #91 and issue #92 the same way (`#91-c2`, `#92-c5`).
- Commit IDs in entries before 2026-11-18 predate that day's history rewrite; the old → new map is in
  [#42-c33].
- **GPU time:** busy time measured under the frame cap is not a cost measure on Apple GPUs, which clock down when
  they have slack. Compare GPU cost uncapped (2026-11-16 evening, "Correction").

## How things are measured

- **Static:** one generated file (`exe_14.c`, 978 functions) compiled with the build's flags, instructions
  counted from `llvm-objdump -d`. Cheap, and shows what the compiler did, but says nothing about which code is hot.
- **Runtime:** `tools/bench/bench.py run <scenario> --mac <build dir> --game <game dir>` on the macOS native
  build. The Mac build now logs `ft <frame> <frame ms> <Present ms> <work ms>`; *work* is the frame time without
  the 60 fps pacing sleep and without D3D9 `Present`, i.e. the game's own CPU time on the presenting thread. The
  60 fps cap stays on, so both sides of a comparison play the same scene.

## Pass classes

`LB_PASSES` and `LB_SKIP_CLASS` name the passes of a frame by class: `shadow` (shadow maps, 512×1024 and
512×512), `refl` (the 960×540 pass), `main`, `depth` (the scene drawn again into a back-buffer-sized R32F target;
replaced by a copy with `LB_DEPTH_COPY`), `fp` (first-person draws), `fx` (effects), `post`, `ui`.

- `refl`, the 960×540 A8R8G8B8 pass drawn before the main pass, is **the deferred sun-shadow mask**, not a
  reflection (settled 2026-11-20, plan item 3). Its size is the back buffer × `iShadowMaskQuarter`/4 (960×540 at
  1280×720 with the low preset's 3), with its own D24S8 depth-stencil. It draws scene geometry with per-object
  world-view-projection and shadow-map rows, writes red only and samples the shadow map; it does not rebuild
  position from depth. Skipping the class (`LB_SKIP_CLASS=refl`) removes every cast sun shadow and nothing else.
  Because it is smaller than the back buffer it is drawn once (mono, with view 0's matrices) under multiview;
  at `iShadowMaskQuarter=4` it is back-buffer-sized and drawn in both views. That mono draw is why per-eye view
  matrices (`LB_EYE_VIEWS`) misplace the right eye's shadows. Earlier readings that called it a reflection
  (2026-11-17) were wrong: the bench trace then looked for a full-screen reconstruct, which these settings do
  not use. #71 renames the class `mask` (`LB_SKIP_CLASS=refl` still works).
- Measured on the M1 (plan item 4, eye views with the measured tangents, Riverwood, ground area, mean absolute
  difference on 0–255): the right eye's shadow error is 17.0 with the mono mask, 3.3 with the mask drawn per eye
  (#71), 3.3 with the mask skipped in both runs, and 2.2 for plain multiview with a mono mask; the same run
  repeated differs by about 1. The remaining 3.3 is not from the mask: the sun glare and haze are also placed
  for the left eye. Item 3's earlier "about 38×" figure is withdrawn: the bench kept the second eye's screenshot
  as `shot-<frame>.bmp` in every stereo result (fixed in #71), so its two layers were the same picture.
- Late eyes turned the eyes after the mask was drawn, so the left eye's shadows stayed put while the picture
  turned; #71 turns them at the first mask draw. `LB_HEAD_TEST=5,0` anchors the head to the camera and does not
  turn the eyes; use `LB_HEAD_TEST=sweep LB_HEAD_GAIN=0` to test late eyes.
- With #71 and #72 no other mono pass misplaces the right eye's picture (2026-11-21, M1, river and Riverwood scenes;
  right eye at run-to-run noise). The 512x512 fp16 target is a 6-face cube map drawn with axis-aligned 90° views;
  the 512x512 water reflection (sky only at low settings) is drawn with a square viewport from the game camera; the
  shadow map is in light space. The one measurable difference left is the shared eye adaptation, computed from
  the left eye: the right eye is 1.6–3.3% darker than its own truth, global, not localised. Kept as is (decided
  2026-11-21): both eyes stay identical in brightness.

## 2026-11-10 — setup

- `gen/` (manifest sha 5b68dc33…) and the game were already on the M1 from earlier work; cloned to a private
  working folder (APFS clones).
- macOS build bootstrapped (`macos/bootstrap.sh`; the DirectX fetch step needs `cabextract`, which isn't
  installed and isn't needed because the game folder already has both DLLs).
- `macos/CMakeLists.txt`: `SKYRIM_GAME_DIR` (the manifest records a path on another volume), `LB_CONST_MEM`,
  `SKYRIM_GEN_FLAGS`. `macos/build_receipt.py`: `begin`/`seal` take `--game-dir`.
- `runtime/platform_sdl.c`: frame pacing log, `LB_FRAMETIMES` and `LB_EXIT_FRAME` on the Mac build too.
  `runtime/d3d9_bridge.cpp` reports the pacing sleep so the work time can be logged.
- `tools/bench/bench.py`: `--mac BUILD_DIR --game DIR` target; summaries and comparisons include work time.

## Static findings (exe_14.c, `-O2 -fno-strict-aliasing -fwrapv`, arm64)

| Variant | Instructions | Loads | Guest-base reloads | Acquire/release |
|---|---|---|---|---|
| baseline (`LB_STRICT_ORDER`) | 569,717 | 177,401 | 64,181 | 18,005 |
| + `LB_CONST_MEM` | 507,596 (−10.9%) | 118,454 | 4,460 | 18,051 |
| + `CPU *restrict c` | 506,565 (−0.2% more) | 117,944 | 4,460 | 18,051 |
| `LB_CONST_MEM`, `LB_STRICT_ORDER` off | 419,422 (−26.4%) | 106,312 | 4,437 | 0 |

- **Guest base reloads confirmed** (brief candidate 1): `MEM` is reached through the GOT and reloaded after
  almost every guest store, 11.3% of all instructions.
- **`restrict` on the CPU pointer doesn't help** (0.2%): the remaining CPU-struct traffic is spills and reloads
  around calls, which `restrict` can't remove. Dropped.
- **Strict ordering is expensive statically** (another 17%): each `TL32`/`TS32` carries an alignment test, a
  branch and a fenced slow path. Tried removing the test: unaligned `ldapr`/`stlr` raise SIGBUS on the M1
  (even inside one cache line), so the test has to stay while strict ordering is on.

## 2026-11-10 — where the time goes (M1, Riverwood, 1280×720 low preset)

Scenario `riverwood-walk-mac`: `coc riverwood` from the main menu, stand 10 s (*idle*, frames 2400–3000), run
forward 20 s (*run*, 3000–4200). The idle phase repeats within about 1%; the run phase varies by about 5%, so
verdicts use idle and report run alongside.

- **The built-in profiler misleads on macOS.** Its SIGPROF samples land mostly on threads in system calls: it
  reported 53% `__psynch_cvsignal` in the world, where a call-stack sample (`sample <pid> 10 1`) shows 31 of
  ~3,000 main-thread samples there. Turning it off (`noprof.txt`) changed nothing measurable (idle work
  10.95 / 11.68 / 11.39 ms against 11.36 / 11.39 / 11.49).
- **Main thread, on-CPU time by where it is spent** (one 10 s sample while standing in Riverwood):
  lifted code 79%, profiler signal handler 7%, locks 4%, indirect-call dispatch 2%, DXVK's D3D9 front end about
  3%. Two worker threads run lifted code about a third of the time; `dxvk-submit` and `dxvk-cs` use 14% and 9%
  of a core. On the M1 the frame is limited by the main thread's lifted code, not by graphics.
- **x87 is the hot part.** 48% of the main thread's lifted-code samples are in functions that use x87, and one
  function, `0x472580` (a plane/sphere test, called from culling), has 23% by itself. SSE register access is
  0.3% of sample-weighted lines, so SSE registers as locals (brief candidate 3) is not worth doing.
- During loading the first 30 s of CPU go mostly to `swtch_pri` (`Sleep(0)`/`sched_yield` spinning), not seen
  once in the world.

## 2026-11-10 — constant guest base (`LB_CONST_MEM`)

- **Hypothesis:** every guest store may alias the global `MEM`, so it is reloaded all the time.
- **Change:** `runtime/x86.h` declares `extern uint8_t *const MEM` when `LB_CONST_MEM` is defined; the generated
  code's target defines it, the runtime (which assigns `MEM` once in `main`) does not. No regen.
- **Static:** −10.9% instructions in `exe_14.c`, guest-base reloads 64,181 → 4,460.
- **Difftest:** not affected (header-only; the harness doesn't define it).
- **Runtime, idle work ms/frame:** baseline 11.36, 11.39, 11.49, 11.65 (mean 11.47); const 11.16, 10.84, 11.16
  (mean 11.05). **−3.7%**; every const run is below every baseline run, but the gap is only about three times
  the run-to-run spread. Run phase: 10.88 / 12.05 / 11.03 / 10.92 against 10.47 / 10.11 / 10.51.
- **Verdict:** keep. Small, free, no behaviour change.

## 2026-11-10 — x87 register cache in the lifter (`X87CACHE`, `LIFT_X87CACHE=0` turns it off)

- **Hypothesis:** the x87 stack lives in `c->st[]` at a runtime index, so each operation is a load and a store
  that can't be forwarded past guest stores, and `fnstsw`/`test` after a compare goes through memory too.
- **Change (`tools/lift.py`):** a function that uses x87 keeps the top index in a local `ft` and, within a
  basic block, the registers it touches in locals `fr0..fr7`, loaded on first use and written back at the end of
  the block and before any call, return or helper that takes the CPU. A compare also leaves C3/C2/C0 in a local,
  which `fnstsw` in the same block reads. `c->st[]`, `c->top` and the condition codes hold the same values as
  before at every point where other code can see them. Runtime: `SPILLF`/`RELOADF` (`lift_prelude.h`),
  `fcompare_sw`/`fstatus_sw`/`fstatus_top` (`x86.h`).
- **Checks:**
  - `tools/difftest.py`: report identical to the unmodified lifter's (1,462 instruction tests). On this Mac the
    unmodified lifter already shows 44 mnemonics with differences, most of them the test reading an empty x87
    register after a pop; the harness also died on SIGBUS from an unaligned atomic until it was taught to
    record a fault as that test's result.
  - New `tools/x87cache_test.py`: 400 real multi-block functions (359 with calls) lifted both ways and run on
    the same random states, callees replaced by a stub that hashes the CPU state it receives and sometimes
    returns a float: 2,133 runs compared, 0 different. Deliberately broken caches (no write-back, no top
    update) give 422 and 271 differences, so the test does see the failure modes.
  - Regenerated code has the same 96,653 functions; 15,235 use the cache.
- **Static:** `0x472580` 130 → 98 instructions, `0x474CD0` 185 → 117. Whole-file totals rise about 1% (the
  top index is stored and reloaded around calls in x87 functions).
- **Runtime, interleaved with the const build (idle / run work ms per frame):**
  const 10.99, 11.30, 11.01 / 10.15, 10.59, 10.12; x87 cache 9.37, 9.45, 9.44 / 8.95, 8.65, 8.72.
  **−15.1% idle, −14.8% run**, far outside the spread. An earlier pair (9.39, 9.31 against 11.29, 11.10) agrees.
  Screenshots at frames 2990 and 4190 show the same spot and view as the const build (the weather differs from
  run to run in either build).
- **Verdict:** keep. Needs a regen (the manifest check enforces that, since `tools/lift.py` changed).
- Three runs taken while the Mac was busy after a login (load average over 100) were discarded.

## 2026-11-10 — native replacement for `0x472580` (plane/sphere side test)

- **Hypothesis:** the function had 23% of the main thread's lifted-code samples, so a native version should
  save several percent of the frame.
- **Change:** `runtime/skyrim_native.c` (new), listed in `HOST_OVERRIDES_SKYRIM` in `tools/lift.py`, so the
  lifter emits the guest body as `f_472580_guest`. It reproduces the lifted body's results exactly, including
  the float temporaries in the argument slot, the stale x87 registers and the condition codes.
- **Check:** new `tools/native_test.py` runs the lifted guest body and the native function on 20,000 random
  states: 0 different. Four deliberate errors, one per result path (behind, between, in front, NaN), give
  2,619 / 14,362 / 1,881 / 1,138 differences.
- **Runtime (idle / run):** x87 cache alone 9.37, 9.45, 9.44 / 8.95, 8.65, 8.72; with the native function
  9.20, 9.31, 9.33 / 8.78, 8.64, 8.63. **−1.5% idle, −1.0% run.** Every native run is below every x87 run in
  idle, but the gain is a tenth of what the sample share suggested.
- **Verdict:** keep, as the worked example of the override mechanism, but it shows the limit of this approach:
  the function's time is not its instructions (98 → about 35) but, most likely, cache misses on the object data
  it reads while culling walks the scene. Hot-function replacement is not the next lever; candidate 8 is closed
  unless a profile shows a function whose cost is computation.

## Running total (M1, Riverwood idle, work ms per frame)

| Build | Mean of 3 | Against baseline |
|---|---|---|
| baseline (`perf-base`) | 11.47 (4 runs) | |
| + `LB_CONST_MEM` | 11.10 | −3% |
| + x87 register cache | 9.42 | −18% |
| + native `0x472580` | 9.28 | −19% |

## 2026-11-10 — lock-free COM object lookup in the D3D9 bridge

- **Hypothesis:** a second profile (after the x87 cache) showed 113 of 2,040 main-thread on-CPU samples in
  pthread mutex slow paths, 109 of them under `com_host`, which takes a recursive mutex on every D3D9 call only
  to index a vector that another thread might grow.
- **Change (`runtime/d3d9_bridge.cpp`):** the id → object table grows in chunks that never move, entries and
  the count are atomics, and `com_host` reads without the lock. Writers (`com_wrap`, `com_forget`) still hold it.
- **Runtime, six interleaved pairs (idle work ms):** before 9.26, 8.93, 9.22, 9.16, 9.38, 9.26 (mean 9.20);
  after 8.72, 8.77, 9.17, 8.77, 9.20, 9.03 (mean 8.94). **−2.8% idle**, lower in all six pairs; run phase
  8.68 → 8.32 (**−4.1%**).
- **Verdict:** keep. Not committed at the time: the file also carried other uncommitted changes.
- **Same profile, other notes:** `0x472580` is still 8% of the main thread as a native function (so its cost
  is the memory it reads), the six-plane loop that calls it (`0xB1B6C0`) another 8%, indirect-call dispatch
  (`rt_call`) 3%.

Running total: baseline 11.47 → 8.94 ms idle (**−22%**).

## 2026-11-10 — `LB_STRICT_ORDER` off (measurement only; the decision is the maintainer's)

- **Build:** same code as the current best (x87 cache, const base, native function, lock-free COM lookup), with
  `-DLB_STRICT_ORDER=OFF`. The executable shrinks from 110 MB to 90 MB.
- **Runtime:** macOS was indexing in the background during every run (Spotlight and media analysis, load
  average 8–12), so the spread is about three times the usual and these are indicative only. Idle work ms,
  interleaved: strict 8.60, 8.84, 9.75, 9.29 (mean 9.12); off 8.17, 8.71, 7.91, 7.82 (mean 8.15).
  **About −11%**, off lower in all four pairs.
- **Failures:** none in five full runs (4,300 frames each, clean exits, no fatal or unimplemented-instruction
  lines). That is far too little to say it is safe: the ordering exists for races between threads, and this
  scenario exercises loading once and then a quiet scene.
- **Verdict:** worth the maintainer's attention as roughly a tenth of the main thread, but needs a quiet-machine
  rerun and long play sessions on several cores before anyone turns it off.

## 2026-11-10 — depth for stereo, and a visionOS engine with the changes

- **Frame structure** (one Riverwood frame, `LB_D3DTRACE` with the new render-target lines): 2,013 draws in
  about 27 passes. Two 512×512 targets (17 draws), a 512×1024 shadow map (268), the 960×540 pass (197; `refl`,
  see [Pass classes](#pass-classes)), the main scene into a 1280×720 16-bit float target (620), then **the scene's depth again into a 1280×720 R32F
  colour target (638 draws)**, effects and first-person passes, the luminance chain, and the final image.
- **Depth capture:** `LB_SHOT` now also writes that R32F target (`depth-<frame>.f32`). Values are D3D depth
  (0.92–1.0 in the test frame, 1 = sky); with the near plane at 15 units the nearest surface is 2.7 m away and
  the median 17 m.
- **Offline stereo** (`tools/stereo_proto.py`, 64 mm eye separation): largest shift 8.9 px per eye at 1280
  wide, 1.9% of pixels unresolved, all at depth edges. The HUD moves with the scene behind it, so it needs its
  own panel. Details in `IMMERSIVE_OPTIONS.md`.
- **visionOS engine:** `ipad/build.py engine --platform visionos` from the regenerated code with
  `LB_CONST_MEM`: `libSkyrimNative.a` sha256 e4849f52…, 143 MB (the previous one, 160 MB, is kept
  locally). Built only; not packaged into the app, not installed, not run.

## 2026-11-10 — a busier scene: `whiterun-market-mac`

- **Why:** the Riverwood route runs into a boulder and stands in a quiet village. The new scenario does
  `coc whiterunorigin` (the city with its townspeople), stands at the gate looking up the street (*idle*,
  frames 1800–2400), runs to the market (*run*), then turns the view there in steps (*pan*, using the new
  scripted look keys `J`/`L` in `runtime/input.c`).
- **Scripting limits found:** a second console command arrives garbled (after the first Return, keystrokes are
  dropped until a movement key is pressed, and the old text stays in the input line), so there is no `tgm`;
  `coc whiterun` lands outside the walls with something attacking, which is why the city cell is used.
- **Current build, quiet machine:** idle 9.52 ms work per frame, run 8.18, pan 6.73.
- **Baseline against current, three interleaved pairs, taken while another session was compiling (load
  average 8–16, so indicative only):** idle 12.90, 12.51, 14.65 against 10.41, 9.87, 9.56; run 12.08, 9.52,
  12.16 against 9.54, 7.97, 7.36. About a quarter less in both, in line with Riverwood's −22%. The pan phase
  isn't comparable: the baseline binary predates the look keys and stands still there.
- Headset versions (`whiterun-market-avp`, `riverwood-walk-avp`) exist with placeholder frame numbers; they
  need one `bench.py calibrate` on the device first.

## 2026-11-10 — a profiler that can be trusted on Apple platforms (`runtime/prof.c`)

- **Problem:** the built-in profiler's SIGPROF samples land on whichever thread the kernel picks, in practice
  one in a system call, so its tables were wrong (53% `__psynch_cvsignal` where a stack sample shows 1%). On
  the headset there is no `sample` tool, so the built-in one is the only view of where time goes there.
- **Change:** on Apple arm64 a sampler thread reads, every 5 ms, the program counter of each thread that is on
  a core (`task_threads`, `thread_info` run state, `thread_get_state`). The 30 s report prints all threads and
  then the main thread alone. Other platforms keep SIGPROF.
- **Check:** main-thread table in Riverwood: `0x472580` 9.0%, `0xB1B6C0` 7.7%, `rt_call` 2.2%, `com_host` 1.8%,
  which matches `sample` on the same build (8%, 8%, 3%). Idle work with it running: 8.71 ms, no different from
  without.
- **Verdict:** keep; it is on by default like the old one (`noprof.txt` turns it off).

## 2026-11-10 — toolchain: guest atomics at unaligned addresses, and a triage of difftest's standing differences

- **Unaligned atomics.** x86 allows `xchg` with memory and `lock`-prefixed instructions at any address; ARM's
  atomic instructions raise SIGBUS on Apple CPUs when the address isn't a multiple of the operand size, which
  would kill the game. difftest hit exactly that (`xchg dword ptr [ecx + 0xe], ecx`, a shape harvested from the
  game). The lifter now emits `GA_XCHG`, `GA_LOAD`, `GA_CAS` and `GA_FETCH_*` (`runtime/lift_prelude.h`): the
  same atomic builtin when aligned, the operation under one process-wide lock when not. difftest: that case now
  matches the reference, nothing else changes. Needs a regen.
- **The other 43 mnemonics that differ from unicorn on this Mac, by cause:**
  - *Flags x86 leaves undefined* (not bugs): `imul`/`mul` (ZF, SF, PF), `shr`/`shrd`/`rcl`/`rcr` with a count
    other than 1 (OF), `bsr` (PF). 44 cases.
  - *The test, not the lifter:* x87 instructions that pop (the epilogue then reads an empty register; 50-odd
    cases), `xchg`/`sbb`/`xlatb` snippets that move the stack pointer or address outside the scratch area,
    `push es`/`push cs`, privileged instructions (`clts`, `lgdt`, `wbinvd`).
  - *A real difference, left alone:* the sign of a generated NaN. `sqrtss`/`sqrtps`/`rsqrt*` of a negative
    number give x86's negative quiet NaN (0xFFC00000) in unicorn and ARM's positive one (0x7FC00000) here; the
    same holds for any operation that makes a NaN. Code that looks only at "is NaN" is unaffected.
  - *Unimplemented:* `paddusw` on an xmm register traps; the game has one such site.
- No integer-result differences, so nothing here suggests a lifter bug affecting the game.

## 2026-11-10 — first headset A/B (M2 Vision Pro, visionOS 27.3, windowed 1280×720)

- **Scenario** `whiterun-market-avp` with `LB_MAX_FPS=120`, so the frame time shows the game's cost rather than
  the 60 fps cap (the previously installed build logs no work column): `coc whiterunorigin`, stand at the gate
  (*idle*, frames 6000–7200), run up the street (*run*). Calibration first: main menu steady at 60 fps,
  thermal state nominal.
- **Builds:** A = the app installed on 2026-11-09 (binary 17339b74…); B = the same launcher with the engine
  from this branch at commit 0b5b053 (binary 11835a06…, engine e4849f52…: x87 cache, constant guest base,
  native `0x472580`, lock-free COM lookup). The owner approved the install and wore the headset.
- **Idle, mean frame ms (fps):** A 12.7 (78), 11.7 (85); B 9.0 (111), 9.0 (111). **About −26%**, two runs a
  side, each B run below each A run by more than the A runs differ from each other.
- **Run phase:** A 9.7, 9.4 ms; B 8.4, 8.4 ms, which is the 120 fps cap, so the gain there is clipped; B's own
  work time is 6.1–6.2 ms.
- `Present` stays at 0.0–0.1 ms in every pacing line, so in the window at this resolution the headset is
  limited by the game's CPU, as on the M1. All four runs exited cleanly at the exit frame.
- **Thermal state:** nominal through both A runs; it moved to fair during the first B run (the fourth
  consecutive run), so B's numbers were taken in the warmer state and are, if anything, pessimistic.
- **Not yet known:** the immersive screen's cost (compositor at 90 Hz plus the tap), busier or combat scenes,
  and long-session thermals. The depth build (`depth-v2`, binary 2569a7db…) was installed at the end of the
  session for the immersive test.

## 2026-11-10 — first immersive runs on the headset (logs only; the depth build came from the separate depth work)

Three sessions of `depth-v2` in the immersive space, logs in `bench-results/avp-immersive-20261110T1258/`:

- **It runs:** tap-only presents, colour and depth exported for all three slots, the compositor at 90 Hz in
  every report but the first (87), depth on in two sessions and off in one.
- **The game's frames don't all reach the display.** With the cap at 120 fps the game's own pacing shows
  110–120 fps in Whiterun, and with the normal cap 60 fps, but the compositor reports 40–51 new frames per
  second in the first case and 45–56 in the second. Depth on or off makes no difference. So the displayed game
  rate sits near 47 fps regardless of how fast the game renders, which points at the frame handoff (when a
  tapped frame counts as ready, or slots being held), not at the game's CPU or the depth pass.
- **CPU isn't short in immersive:** at the 60 fps cap the whole process uses about 90% of one core and the main
  thread 22–25%.
- The new profiler's tables appear in these logs, so it works on the device.
- Thermal state went from nominal to fair once, about two minutes into the second session.

## 2026-11-10 — ThinLTO for the generated code

- **Hypothesis:** inlining lifted functions across the 140 generated files removes spill/reload pairs at
  direct calls.
- **Change (build only):** `-DSKYRIM_GEN_FLAGS=-flto=thin` and `-flto=thin` on the link, in
  `macos/build/perf-lto`. The generated objects are bitcode; the link finished without memory trouble on the
  8 GB M1 (2 LTO threads, cache on disk).
- **Runtime, Whiterun idle work ms, interleaved (first pair dropped: load average 17):** without 9.52, 9.54;
  with 9.12, 9.48, 9.12 (and 9.33 on its warm-up run). Run phase 7.46, 7.52 against 7.08, 7.40, 7.11.
  **About −2 to −4%, and not in every run.**
- **Verdict:** not adopted. The gain is at the edge of the noise and it would complicate every platform's
  build. It also says something about the call-overhead idea in general: the compiler's own cross-file inlining
  buys little here, so a lifter-side register analysis would have to do much better than inlining to be worth
  its risk.

## 2026-11-10 — second immersive session on the headset (`depth-v5`, about 7 minutes of hand play)

Log in `bench-results/avp-immersive-20261110T1458/`. Build: app 8b3bd810…, engine f3c22183… (this branch's engine work including the
unaligned-atomics fix, plus the depth work's two-frame mailbox, five tap slots, depth scale 0.25 with
tear handling, and flat menus).

- **The handoff fix works.** Of 77 ten-second reports, 49 show 60 game frames per second reaching the display
  and another 20 show 53–59; the rest are loading. The game's own pacing lines have the same shape (64 of 80 at
  60 fps), so the display now follows the game. In the first session it sat near 47 whatever the game did.
- The compositor presented at 90 Hz in 76 of 77 reports (84 in the other).
- **Menus:** 18 changes logged. Flat with 3 open/1 pausing, 4 open/1 pausing, 5 open/2 pausing, and with 2 or
  3 open and none pausing (non-pausing menus, as the rule intended); depth with only the HUD open.
- **CPU:** the process used 43–70% of one core, the main thread 21–28%. Thermal state stayed nominal.
- **The wearer's verdict:** "Much better." The screenshots show clean edges on a rock and the sword at the
  reduced depth, and a flat main menu.

## 2026-11-10 (evening) — heavy combat scenario (`boss-fight-mac`) and its first profile

- **Scenario:** `tools/bench/scenarios/boss-fight-mac.json`, run with `--env LB_VPAD=0`. `coc whiterunorigin`,
  then at frame 1900 the console runs `bat benchboss`. `benchboss.txt` sits in the game folder (private, not in
  git) and contains:
  `tgm` / `fw 000C8220` (storm) / `player.placeatme 000F811C 1` and `000F811A 1` (two high-level dragons) /
  `00039D21 6`, `00037C47 4`, `00039D5E 4` (bandits: melee, archers, mages) / `00023AA8 2` (storm atronachs).
  Form IDs were read from the local Skyrim.esm by editor ID.
- **Two harness facts (observed):** with the virtual pad on, the A in `bat` acts as stick-left and garbles the
  command, hence `LB_VPAD=0` (and no scripted turning); that is probably also why a second console command used
  to arrive garbled. `coc` inside the batch file together with the spawns hung the load at the first frame.
- **Result, M1, low preset, 1280×720:** before the spawn 11.4–11.5 ms of work per frame (60 fps). During the
  fight, work per frame over four runs: early phase 31.8 / 26.1 / 14.2 / 46.0 ms, late 16.7 / 30.7 / 17.1 /
  45.5 ms, with single frames of 0.4–4 s. **Indicative only:** the fight isn't deterministic, and another
  session was running the game on the same Mac during at least the last two runs. What is safe to say: this
  scene drops the M1 from 60 fps to roughly 20–40, with hitches, where Whiterun without the fight holds 60.
- **Profile (`sample`, 12 s early and 10 s late, one run, the polluted one):**
  - Main thread on-CPU only 37% of the time; it waits on a condition variable for 34%. Two worker threads run
    lifted code at 64–67% of a core each. So the fight is limited by the game's job threads as much as by the
    main thread; lifter-wide gains (x87, memory ordering) apply to all three.
  - **Audio mixer thread** (`engine_main` / `route` / `next_frame` in `runtime/xaudio2.c`): 38–40% of a core
    in both samples. Native runtime code, not lifted. Not measured in a calm scene yet.
  - **Our own profiler report:** the watchdog thread's `prof_report` → `prof_table` calls `dladdr` once per
    sample; in the early sample it used 56% of a core (1,463 of 2,587 ms-samples). It runs on its own thread,
    so it doesn't show in frame work, but it is a core's worth of heat while it runs.
  - `dxvk-cs` spent 52% of the early sample in `swtch_pri` (a yield spin), gone in the late sample; probably
    waiting on pipeline compiles for the new actors. Not investigated.

## 2026-11-10 (evening) — "exempt stack accesses from strict ordering": already done, closed

- Idea: strict ordering costs about 11% (indicative); stack memory is thread-private, so skip it there.
- Read `tools/lift.py`: `stack_op` already exempts `esp`-based operands, `ebp`-based ones in functions with a
  frame pointer, and `fs:` (TEB). In `exe_14.c` (gen-x87) there are 18,216 ordered accesses against 44,431
  plain ones, and none of the ordered ones is `esp`- or `ebp`-based.
- What remains ordered is heap and global memory, plus stack memory reached through another register, which
  can't be proven private per instruction. No further safe cut here; the choice is still strict on or off,
  which is the maintainer's.

## 2026-11-10 (night) — preset sweep on the M1, and the profile at ultra

Whiterun market scenario, 1280×720, build `perf-x87` (rebuilt 20:17 from the head-tracking checkout, with
`LB_PRESET`), one run per preset. Not a quiet machine: system daemons used 1.6–4.3 cores before each run
(`audiomxd` pinned at 75%, `configd`, the ANE compiler). The low run's idle figure (9.62 ms) matches the quiet
baseline from earlier (about 9.5), so the noise is small at least there. Work = ms per frame outside Present
and pacing sleep; GPU = DXVK's busy time per frame (last three 10 s windows of each run).

| preset | idle (city gate view) | run | pan (market) | GPU ms/frame | fps in idle |
|---|---|---|---|---|---|
| low | 9.6 | 7.6 | 5.5 | 9.7–10.0 | 59.5 |
| medium | 10.6 | 8.5 | 5.6 | 10.5–13.2 | 59.6 |
| high | 13.1 (p95 16.9) | 11.3 | 6.3 | 10.2–12.4 | 59.1 |
| ultra (`veryhigh`) | 19.3 | 15.5 | 6.9 | 11.2–15.9 | 51.6 |

- CPU is the first limit at every preset: low → ultra doubles the work in the long view (9.6 → 19.3 ms) while
  GPU time goes from about 10 to at most 16 ms. High just holds 60 fps on the M1; ultra doesn't.
- The cost is in the view: looking down the street from the gate doubles, standing in the market barely moves
  (5.5 → 6.9). That points at draw distance and shadow settings (more objects through culling and draw
  submission), not per-pixel quality.
- An earlier pair of runs on a starved machine (3+ cores of other load) read 23–31 ms of GPU per frame at
  ultra. That was the starvation, not the GPU; discard it.
- **Profile at ultra** (`sample`, 14 s in the pan, starved run, so shape only): main thread 66% on-CPU, of
  which 87% lifted code and 8% DXVK's front end; top entries `f_472580` (culling test, already native) 5.6%,
  `com_host` 5.3%, then `f_B1B6C0`, `f_CAFD70`, `f_F531CC`, `f_CB0090`. Two job threads at 50–63% of a core in
  lifted code. Same picture as low, more of it; nothing new takes over.

## 2026-11-11 (overnight) — profile-guided build of the generated code, and preset repeats

Unattended batch on the M1 (`perf-x87` as the base). The machine was never quiet (`audiomxd` and `configd`
stuck busy), so each run waited 240 s and ran anyway. Instrumented build with `-fprofile-instr-generate`,
trained on the Whiterun, Riverwood and boss-fight scenarios (continuous mode, `%c` in `LLVM_PROFILE_FILE`,
because the game leaves through `_exit`), then `-fprofile-instr-use` (`perf-pgo`).

Whiterun, work ms per frame, four interleaved pairs; one pair dropped because my own builds overlapped it:

| phase | base (mean of 3) | profile-guided | change |
|---|---|---|---|
| idle (long street view) | 9.96 | 9.28 | −7% |
| run | 7.67 | 7.29 | −5% |
| pan (market) | 5.33 | 4.91 | −8% |

- Run-to-run spread on the base is about ±4%, so this is a real but modest gain. One profile-guided pan run
  read 9.73 ms against 4.8–5.0 for the others (dropped as an outlier, cause unknown).
- **Boss fight: no visible difference.** Overall work 12.5 / 14.2 / 12.5 ms on the base against
  14.2 / 15.5 / 11.7; the scenario varies more between runs than any effect of this size.
- The boss fight now holds 57–59 fps on the M1 (20–40 before the audio and profiler fixes on
  `visionos/head-tracking`).
- Not adopted yet: it needs a profile checked in or regenerated per build, and the visionOS engine would
  need the same profile applied. Worth it only if the headset shows the same few percent.

Preset repeats on the base (idle work ms, two runs each): low 9.4 / 9.7, medium 10.7 / 10.6, high 12.2 / 12.1,
ultra 17.1 / 15.3. They agree with the earlier sweep except ultra, which read 19.3 then on a busier machine.

## 2026-11-11 (overnight) — DXVK: pipeline compiles no longer hold the pipeline lock

Boss-fight sample: the DXVK command thread spent 1342 of 2587 samples yielding in the spinlock that
`DxvkGraphicsPipeline` held across a Metal pipeline compile. Vendored DXVK is 1.9.2; MoltenVK 1.4.2 has no
graphics pipeline library, and DXVK 2.x dropped the state cache, so upgrading isn't the fix. Changed
(`dxvk_graphics.{h,cpp}`): the lock is a mutex, the instance list is a `std::deque` (stable addresses), and
an instance is compiled outside the lock; a second thread wanting the same instance waits on a condition
variable. Opt-in `DXVK_ASYNC=1` (`dxvk_pipemanager`, two worker threads) skips draws whose pipeline isn't
ready instead of stalling. Measurements are queued (`cs-`, `async-`, `cold-` runs); results to follow here.

## 2026-11-11 (overnight) — where the lifted code's time goes, per instruction

From saved `sample` files, attributing samples to instruction offsets within lifted functions:

- 18–28% of lifted-code samples land on a function's **first instruction** (12% in the boss fight). The
  profile is flat (1,300+ functions, top 50 = 30%) and the text is about 95 MB, so this reads as instruction
  cache and branch-target misses on entry. To confirm with CPU counters before acting on it.
- About 15% is the entry loads of guest registers from the CPU struct, 4–5% reloads after calls, 2% spills.
- 70% of guest memory accesses are stack accesses.
- Ordered loads compile to `ldapr` with the macOS and visionOS deployment targets but to `ldar` (stronger,
  slower) with the iOS default. Worth telling upstream.

Two experiments from this:

- **Order file** (`-Wl,-order_file`, 5,390 hot functions from samples, relink only → `perf-order`). Boots;
  A/B queued (`ord-` runs).
- **Pinned guest registers** (`LB_PINNED_REGS`, off by default): the eight guest registers live in x21–x28
  as global register variables, generated code built with `-ffixed-x21 … -ffixed-x28`, the runtime enters
  lifted code through an assembly trampoline (`rt_enter_guest`). Removes the entry loads, spills and reloads
  between lifted functions. **Does not work yet.** Two bugs found and fixed, both from the compiler taking
  x21–x28 as preserved across calls (they are callee-saved in the host convention): a repeated register
  write after a call was dropped (fixed with an empty asm clobber after every call, `REGS_CHANGED`), and
  the marker for indirect calls sat after a branch join. It still crashes at the same point every run
  (`f_A50D50` reached with a null `this`, from `f_C686D0`); the unpinned build from the same generated code
  boots. Diagnosis continues; `LB_TRACE_ENTRY` (per-thread function-entry trace) was added for it, but heap
  addresses differ between runs, so traces diverge for innocent reasons within a few hundred calls.
  Later the same night:
  - Every call form in the generated code was checked to be followed by the right hand-over, and no host
    code in the Skyrim build calls lifted code except through `rt_enter_guest`.
  - With **all** generated code at `-O0` the pinned build boots (3 of 3); fully optimised it crashes (3 of 3).
    So it is tied to optimisation, not to the hand-over design.
  - Bisecting by file and then by function (linking `-O0` and `-O2` objects together, `#pragma clang optimize
    off` per function) did **not** converge: the same mixed binary crashed three times and, minutes later,
    booted. It pointed at `f_918B10` in `exe_26.c`, whose optimised machine code I read against the C line
    by line and found correct. `-O1`, `-fno-inline`, `-fno-optimize-sibling-calls` and disabling AArch64
    redundant-copy elimination don't change the full-file result.
  - So either there are several miscompiled functions on paths the game takes at random, or the failure
    depends on timing or on values that differ between runs. Not resolved. `LB_PINNED_CHECK` (registers and
    CPU struct compared at every entry and return) is in the prelude, untried.
  - Next steps when picked up: a deterministic start (fixed seed, no intro video) so bisection is
    trustworthy; `tools/difftest.py` built in pinned mode; a 10-run tally per configuration.

Ruled out tonight, with reasons: box64's CALL/RET optimisation (ours are already host calls), using the host
stack pointer for `esp` (−2.4% instructions statically, not worth the risk), the hardware TSO bit (not
available to ordinary processes), a newer MoltenVK (nothing relevant), a DXVK upgrade (see above).

Bug in the batch itself: the stage scripts waited on each other with `grep "a\|b"`, which macOS's grep
doesn't treat as alternation, so stages 2–5 sat idle from 01:20 to 02:36 before I noticed and restarted them.
The `cs-`, `async-` and `cold-` runs made between 02:51 and 03:56 are **not usable**: the pinned-register
bisection (compiles, links and test runs, even at background priority) ran alongside and the baseline read
18–23 ms where stage 1 read 12–14. The queue was stopped and restarted at 04:20 with nothing else running.

### Clean rerun, 04:30–07:07 (nothing else running; `audiomxd` still at ~110% throughout)

Work time per frame in ms, mean of runs (per-run values in `bench-results`, labels `cs-`, `async-`, `cold-`, `ord-`).

| Comparison | Scenario | Baseline | Variant | Verdict |
|---|---|---|---|---|
| DXVK lock fix (`perf-cs`), 4 pairs | boss fight overall | 21.55 | 20.86 | within noise (runs 17.6–22.3; one fast outlier carries the mean) |
| DXVK lock fix, 1 pair | Whiterun overall | 14.94 | 14.92 | no change |
| `DXVK_ASYNC=1`, warm cache, 3 runs | boss fight overall | 21.55 | 22.36 | no gain |
| Async vs sync, cold cache, 3 pairs | boss fight overall | 21.19 | 21.69 | no change; frames over 50 ms 23 → 19 (weak) |
| Order file (`perf-order`), 4 pairs | Whiterun overall | 13.76 | 14.50 | no gain, possibly worse (two runs with extra hitches) |
| Order file, 3 pairs | boss fight overall | 22.85 | 24.57 | no gain (one run with 77 frames over 50 ms) |
| Order file, 2 pairs, ultra | Whiterun overall | 15.45 | 16.09 | no gain |

None of the three helps on the Mac. The cold-cache async signal from the discarded data (17.9 vs 23.2 ms) did
not reproduce. The order file is dropped; the DXVK lock fix is harmless and stays as a correctness-neutral
change only if the maintainer wants it; `DXVK_ASYNC` stays off. Of the overnight work, only the profile-guided
build (−5 to −8% in Whiterun) measured as a gain.

## 2026-11-11 (morning) — pinned guest registers: boots, and the first A/B

**Cause of the crash.** Three LLVM code-generation passes miscompile code that writes the reserved registers
x21–x28. Found by bisecting compiler passes over the whole build (the same flags for all generated code),
which, unlike mixing `-O0` and `-O2` objects, gave the same answer every run:

| Generated code built with | Boots to frame 200 |
|---|---|
| `-O0` | 3/3 |
| `-O2` | 0/3 |
| IR optimiser off (`-Xclang -disable-llvm-passes`), `-O2` code generation | 0/3 |
| the same, plus every optional machine pass off | 3/3 |
| the same, plus only `-disable-postra-machine-licm` | 2/2 |
| `-O2`, `-disable-postra-machine-licm` | 0/4 |
| `-O2`, every optional machine pass off | 2/2 |
| `-O2`, `-disable-postra-machine-licm -disable-early-ifcvt -aarch64-enable-ccmp=false` | 2/2, then 5/5 |
| the same without either of the last two | 0/2 each |

All three move or speculate instructions (hoisting out of loops, turning branches into conditional selects
and conditional compares). The likely mechanism is that they treat a write to a reserved register as free to
move, because reserved registers are not tracked as live; **not confirmed in the assembly**. Register
allocator choice, coalescing, scheduling and copy propagation were tried and are not the cause. The three
flags are now set by `LB_PINNED_REGS` in `macos/CMakeLists.txt`. Their cost applies to all generated code and
is included in the numbers below.

**A/B**, `perf-pin` against `perf-x87` (which lacks only the DXVK lock change, measured as noise), alternating
runs, work ms/frame, overall mean. `audiomxd` was still busy.

| Scenario | Baseline runs | Pinned runs | Mean | Pairs won |
|---|---|---|---|---|
| Whiterun market | 14.22, 14.18, 14.86, 12.50 | 13.79, 12.94, 11.35, 11.51 | 13.94 → 12.40 (−11%) | 4/4 |
| Whiterun, very high preset | 14.01, 12.71 | 11.53, 11.64 | 13.36 → 11.59 (−13%) | 2/2 |
| Boss fight | 17.76, 18.00, 20.82 | 17.06, 18.37, 20.15 | 18.86 → 18.53 (−2%) | 2/3 |
| Riverwood walk | 19.66 | 19.22 | −2% | 1/1 |

Verdict: **a real gain in Whiterun, size uncertain.** Every Whiterun pair favours the pinned build (6 of 6),
but the ranges overlap and both builds drift by 2 ms between runs, so read it as "probably 5–10%", not 11%.
Boss fight and Riverwood are within noise. All ten pinned runs ran to their exit frame, the first full-length
runs of this build. Not tested: the headset, long play sessions, saves made under one build and loaded under
the other, and pinned together with PGO.

## 2026-11-12 — stack slots as C locals (`LIFT_SLOTS=1`), first version, corpus only

- **Hypothesis:** 70% of guest memory accesses are stack accesses (entry above), and every one is a load or
  store through `MEM` that no later guest store lets the compiler forward or drop. In functions whose stack
  address never leaves them, the slots they read back can be C locals.
- **Change:** `tools/stackslots.py` (stack heights, escapes, cells), `LIFT_SLOTS=1` in `tools/lift.py`,
  `SL_*` macros in `runtime/lift_prelude.h`. Off by default; with it off the lifter's output is byte for byte
  what it was. Design, proofs and assumptions: `docs/STACK_SLOTS.md`.
- **Correctness (x86 corpus, x86-64 Linux host):** 300 generated programs × 4 levels plus the hand-written
  `tests/aot/x86stack/` set, clang and gcc, push-args, `-mrtd` and frame-pointer variants: all agree with
  the emulator in the plain, promoted and checking builds. Removing a safety rule makes programs fail
  (table in the doc). **Pinned builds not run** (arm64 only).
- **Effect on the corpus:** −5% arm64 instructions, −10% loads, −9% stores (static, `-O2`); −10% run time
  of the lifted code on the x86-64 host. Not measured on the game or on Apple hardware.
- **Next:** run the lifter over the game with `LIFT_SLOTS=1` and read `exe_slots.json` (how many functions
  qualify, and why the rest don't); boot the `-DLB_SLOT_CHECK` build and play through the Whiterun and
  boss-fight scenarios; then A/B the normal build. The two biggest reasons a function might not qualify in
  MSVC code are listed in the doc with what would recover them.

## 2026-11-12 — stack slots: float locals

- **Change:** x87, SSE and MMX loads and stores of stack slots now use the promoted cell's local (bit casts
  `sl_f32`/`sl_u32`, cells up to 8 bytes for doubles). Same switch, `LIFT_SLOTS=1`; output with it off is
  still unchanged.
- **Correctness:** float programs are checked against the plain lifted build (`x86corpus.py --reference
  plain`), since the emulator's x87 is 80-bit: 63 programs, x87 and SSE, clang and gcc, all identical.
- **Effect on float corpus programs, clang `-O2`:** about −18% arm64 instructions, −17% loads, −21–24% stores
  (static); −19% run time on the x86-64 host. Integer programs unchanged from the first entry. Not
  measured on the game; Skyrim's x87 code spills floats to `[esp+N]` constantly, so this is the part most
  likely to show up there.

## 2026-11-13 — depth pass and shadow-mask trace, motion simulation, stack slots on the game, MetalFX (Linux and the M1; #21)

- **No INI key removes the second scene-depth pass.** Linux desktop build (x86, DXVK, RTX 4070), low, 1280×720,
  Riverwood, weather pinned: the R32F pass is 638 draws under all 16 settings tried. `bDoDepthOfField=0` removes
  four blur passes only; `bFloatPointRenderTarget=0` makes the main target A8R8G8B8; `iShadowMaskQuarter=1`
  shrinks the 960×540 pass to 320×180 with the same 143 draws; `bUseWater=0` crashes. The R32F texture is read by
  the 16-draw pass after it, the effects pass, and the final composite when depth of field is on. This led to
  `LB_DEPTH_COPY` (2026-11-16). ([#21-c2])
- **Following the player between frames, simulated** on an 80 s recorded route (Linux, about 136 fps, replayed
  at a 90 Hz display): judder while moving 1.53 cm with the path against 5.06 cm holding the newest frame at
  42 fps, 1.59 against 6.42 at 29 fps; how far the picture trails is unchanged at 42 fps (21.8 against 21.4 cm).
  ([#21-c2])
- **Stack slots on the game (`LIFT_SLOTS=1`): no measurable gain.** After two fixes it runs clean. Six
  boss-fight runs each: 11.55 against 11.45 ms work (−0.9%, inside the spread); Whiterun 8.95 against 8.90. An
  earlier three-run −7.5% did not reproduce. The memcpy/memmove discovery fix gained nothing either. Three
  boss-fight runs per arm are too few on the M1 (sd 2–9%): use six or more, alternating. PGO on top of pinned
  registers: no gain. ([#21-c3])
- **MetalFX's temporal scaler is unavailable on visionOS.** In the 27.2 device SDK the temporal scaler, the
  denoised scaler, the frame interpolator and their `MTL4FX` versions are `API_UNAVAILABLE(visionos)`; the
  spatial scaler is available. ([#21-c4], [#21-c5])
- **A hand-written temporal resolve** (numpy, real frames, half-size input): about +6 dB over one upscaled frame
  standing still, at or below one frame while moving through foliage. Not ported. ([#21-c7])

## 2026-11-14 — the first-person draws (M5, Riverwood, low preset, 1280×720; twcclegg/skyrim-apple#23 chunk 1.1)

Traced with `LB_D3DTRACE` (now with draw numbers, viewports, the world camera at each Clear, and several frame
ranges) in three states: empty hands (`riverwood-walk-mac`), and an iron sword with Flames readied (scripted with
`tools/stereo_capture.py` and a private config, world slowed with `sgtm 0.02`). Checked by skipping draws
(`LB_FP_SKIP`, below) and comparing `LB_SHOT` pictures of neighbouring frames.

- **What marks them:** the first-person camera's projection. The game sets `D3DTS_PROJECTION` before each pass
  even with shaders; the first-person one has near plane 5 (`_43 = -5.00007`), the world's 15. The world
  NiCamera's frustum is unchanged meanwhile (near 15), so reading it does not help. Same field of view here (65).
- **Three places per frame, the same meshes each time** (sword and Flames: 10 + 5 + 14 = 29 draws; empty hands:
  10 + 5 + 10 = 25, nothing visible on screen):
  - *mask:* in the 960×540 pass (the `refl` class), depth only, then red only. Skipping them changes only the
    shading on the hands and sword, so this pass is most likely the screen-space sun-shadow mask, not a reflection.
  - *prepass:* first in the main pass, colour writes off: the hands' depth, so the world is not drawn behind them.
    Skipping it changes nothing visible (the late pass covers the area).
  - *late pass:* after the world's effects and the sun's first occlusion query, before tone mapping:
    `Clear(ZBUFFER)` on the 16-bit float scene target (the world's colour stays), the projection with near 5,
    the lit meshes (5) and **the flame (3 additive draws) inside the same run**, with Flames also one draw into a
    cleared back-buffer-sized A8R8G8B8 target; then `Clear(ZBUFFER)` on the R32F depth target, whose colour (the
    world's depth) is **not** cleared, and the 5 opaque meshes again, writing their depth over the world's. Then
    the scene target with the world's projection (the sun's second query) and the post chain.
- **Skipping everything first-person** removes the hands, sword and flame and the glow above the hand; nothing else
  changes beyond frame-to-frame foliage noise. Skipping only the late pass leaves flat silhouettes in the clear
  colour (the prepass kept the world out). The flame's light on the ground is world shading and stays.
- **Third person:** no Clear of depth only and no near-5 projection: 0 first-person draws. **Tab menu in first
  person:** the game keeps drawing all 29. **Loading screen:** it has a Clear of depth only before its model, but
  with the world's near plane; not counted.
- **Detector** (`d3d_first_person()`, `skyrim_first_person_pass()` with the kind, `skyrim_first_person_listen()`):
  on from such a Clear until a projection with another near plane or a target that is not back-buffer-sized, which
  learns the near plane; elsewhere on whenever the projection set last has that near plane. `LB_PASSES` counts all
  of them as `fp` (they were `main`, `refl` and `fx`), and `LB_PASSES=2` logs an `fpdbg` line per frame. Class
  totals still equal the `ft` draw count (checked on 1,847-, 1,852-, 1,947- and 2,075-draw frames).
- **The 57 missing effect draws in alternate-eye mode are the weather, not stereo.** On this branch, plain mono
  runs gave 146 (`fp` now 10 of them) or 203 effect draws per frame depending on the run, and so did
  `LB_STEREO_EYE_UNITS=2.24` alone; the 203 runs have an overcast, cloudy sky in their screenshots, the 146 runs
  (including the alternate-eye one) a clear one. Which draws they are is not pinned down: the cloudy run's 180-draw
  effects run is mostly one alpha-blended shader without depth writes (142 draws); no clear-sky trace was taken.

## 2026-11-14 — first-person-only stereo and the offline hybrid (M5, 1280×720; twcclegg/skyrim-apple#23 chunk 1.2)

What a hybrid would look like (true per-eye hands, weapon and spell effect over the reprojected world), built
offline before any compositor work.

- **`LB_STEREO_PASSES=firstperson`:** in stereo triplets the eye offset is on only while the first-person flag
  is (every kind: mask, prepass, late colour, the fire's target, depth), zero for the rest of the frame. The
  bridge switches it as the flag changes; DXVK reads the value per draw. DXVK sees the same variable but treats
  anything other than `size` or `all` with its default rule, so there is no clash. The mask is shifted too: it is
  sampled at the hands' screen position when the late pass lights them. Riverwood: L and C differ in 10 pixels
  of a 250-pixel-wide strip with no first person in it, against about 179,000 overall.
- **`LB_STEREO_HYBRID=1`** (`tools/stereo_capture.py --hybrid`): six frames per base, all at one game moment
  (the clock is held at 1 µs per frame, as `LB_VR180` does): full-stereo L, R and C, first-person-only FL and FR,
  and W (the centre with every first-person draw skipped), with depth for C, FL, FR and W. The hold works:
  |W − C| outside the hands is 0.11 (Riverwood) and 0.04 (Whiterun) on a 0–255 scale. |FL − L| inside the hands
  is 0.05–0.19, so the first-person-only shift draws the same hands as full stereo.
- **The layer** (`tools/stereo_hybrid.swift`): opaque wherever FL's R32F depth differs from W's (the late
  pass's depth draws), otherwise max(0, FL − W) as additive (the flame and its heat haze). The hybrid is the layer
  over the immersive shaders' reprojection of W; (c2) puts it over the reprojection of C, with the centre's hands
  left in.
- **Numbers** (`tools/stereo_compare.py --hybrid`, mean |x − true| per eye, 0–255; disparity x_L − x_R in pixels;
  3 groups each, which agree to within a few tenths):

  | | reprojection (b) | hybrid (c) | hybrid over C (c2) |
  |---|---|---|---|
  | Riverwood, spell hand and flame crop, L / R | 17.4–17.7 / 15.7–16.3 | 4.6–4.8 / 3.2–3.3 | 7.4–7.5 / 7.4–7.9 |
  | Riverwood, sword crop | 7.5–7.7 / 8.5–8.6 | 0.53 / 1.9 | 2.6 / 4.3 |
  | Whiterun, sword crop | 5.7 / 6.2 | 0.94 / 1.9 | 2.3 / 3.7 |

  | disparity, px | true (a) | reprojection (b) | hybrid (c) |
  |---|---|---|---|
  | flame, centroid of the additive layer | 84–86 | 11–12 | = (a) |
  | flame, block matching on the pictures | 89–95 | 9.4 | 89–94 |
  | spell hand (Riverwood) | 98 | 32 | = (a) |
  | sword (Riverwood / Whiterun) | 101 / 97 | 33 / 32 | = (a) |

- **Reprojection places the first-person meshes 3× too far.** The R32F target stores 1 − near / z, and the
  compositor decodes it with the world's near plane (15), but the hands' depth was written through the
  first-person projection (near 5), so z comes out 3× too large: 98 px becomes 32 (hand at about 0.5 m shown at
  about 1.5 m). The flame writes no depth at all and gets the disparity of the ground behind it (about 10 px).
- **What it looks like.** (b): the flame and hand sit almost flat on the ground behind them, the sword's
  texture is stretched sideways along its edges, and the hand's edge drags the ground with it. (c): hands,
  sword and flame are indistinguishable from (a). What is left is the reprojected world's own error (foliage
  edges, disocclusions at the frame edge) plus a faint seam around the flame where the heat haze moves world
  pixels. Additive differencing under-adds glow over bright pixels. (c2): a second, ghost copy of the sword and
  hand beside the true one, so the mono hands must be kept out of the world image.
- **What the offline hybrid gets for free that a compositor would not:** the layer is cut from tone-mapped
  frames of one exposure, so tone mapping, eye adaptation and bloom match. Shadows on the hands come from the
  game's own sun-shadow mask. The flame's light on the world is in W (it is a light, not a first-person draw).
  The real layer (chunk 1.3) is drawn before tone mapping into its own target and has none of this unless the post
  chain runs for it. Its alpha also has to come from the pass itself, not from a depth difference.

## 2026-11-14 — motion replay, foveated render, MetalFX, strict-order traps, cull prefetch, native math, audio, pipeline cache (#21)

- **Motion replay of a real camera log** (Mac, Whiterun, recorded at 42 fps, 90 Hz display simulated): step
  error while moving 2.26 cm with the path against 4.73 cm held at 41.8 fps, 2.25 against 7.70 at 22.7 fps. The
  path trails slightly more: +0.5 cm at 42 fps, +4.8 cm at 23. The route has no turning. ([#21-c10])
- **Foveated game render** (the M5, prototype MoltenVK patch, Riverwood, low): geometry, HUD and menus are right,
  shadows are not (a second, displaced copy), inferred to be shaders that turn `VPOS` into a lookup with the
  logical size (24 of 137 pixel shaders read `vPos.xy`). Under a rate map Metal gives fragment position in
  physical texels and the scissor in screen space. GPU: mapped 2560×1440 3–7% below uniform at 120 fps and
  0–13% at 60 fps; inconclusive, since the measure barely separates 1280×720 from 2560×1440 at low. ([#21-c11])
- **MetalFX temporal at 2× on the M5** (macOS, frame dumps, walking through tall grass): 23.78 dB with 60% of
  the fine detail, against 23.61 dB / 64% for one bilinear frame and 23.04 dB / 106% for the spatial scaler;
  standing still 5 dB closer to the full-size frame than either. Not worth headset time for foliage. ([#21-c14])
- **`LB_STRICT_TRAP`** (no inline alignment test; 16-byte-crossing accesses handled in the SIGBUS handler; 18
  hot copy functions keep the test; traps 2.9 million → 400–500 per run). Without pinned registers: phase means
  2–4% lower (boss fight overall 12.55 → 12.31 ms, 6 runs each), each about one sd. With pinned registers: boss
  fight overall −1.3%, calm −3.6% (8.67 → 8.36 ms, sd 0.18 / 0.05), Whiterun −1.6%. A small real gain, 1–2%
  overall. Not run on visionOS. ([#21-c15], [#21-c20])
- **Prefetch in the cull walk** (`-DLB_PREFETCH` at `0xB19EB0`): Whiterun −0.3%, boss fight −1.3%, inside one
  sd. The walk is pointer chasing; closed. ([#21-c16])
- **Native math on the M5** (Xcode 27.3 beta, six rounds): −8.7% Whiterun idle and −12.2% boss calm against its
  base in every round; combat phases within noise. The Xcode 27.3 build of `main` was 13–14% faster on static
  phases than the 27.2 build (not interleaved; compare only builds from one Xcode). ([#21-c17])
- **Audio mixer:** about 10% of a core in the boss fight now (asleep for 4,365 of 4,836 samples); the earlier
  34–40% predates the mixer's fast paths. Struck. ([#21-c18])
- **Persisting the Vulkan pipeline cache:** no change in wall time, CPU time or frames over 33 ms (Whiterun).
  Struck. ([#21-c19])

## 2026-11-15 — first-person depth in the world's encoding (M5, Riverwood, 1280×720 low; twcclegg/skyrim-apple#23)

The R32F scene-depth target that the immersive screen reprojects holds d = P33 (1 − near/z) through whichever
projection drew the pixel. The world uses near 15; the late first-person pass (arms, weapon, spell hand) writes its
depth through its own camera with near 5, so hands and weapons were reprojected about three times too far away.
`runtime/d3d9_bridge.cpp` now detects those draws (a Clear of depth only on a back-buffer-sized target after the
main pass, confirmed by a projection whose near plane is not the world's) and, for the draws into the R32F target
only, binds a bytecode copy of the game's pixel shader whose output is `A d + B` (here 3.00008 d − 2.00009, from
the projections the game sets). Vertex shader, z-buffer, depth test and compositor unchanged. On by default;
`LB_FP_DEPTH_SCALE=0` turns it off, `=off@F,...` off on frames F only.

Measured with a scripted scene (`coc riverwood`, `bat fpflame`: iron sword and Flames readied; `bat stereofreeze`:
`sgtm 0.02`, HUD off), two runs with the fix on, one with `LB_FP_DEPTH_SCALE=0`, one with `off@2900`:

- **Depth on the first-person pixels** (101,140 px: (1 − d) on/off ratio 2.5–3.5 between frames 2901 and 2900 of the
  `off@2900` run, eroded by 2 px): decoded with near 15, median distance 99.1–99.6 units without the fix and
  33.0–33.9 with it. The ratio is 2.998 within one run (frames 2901/2900) and 3.0006 / 2.9996 between the second
  fix-on run and the fix-off run (frames 2900 / 3000). Disparity for a 64 mm eye separation (`stereo_proto.py`'s
  formula, 80.7° across): 34.0 px → 101.4–102.2 px.
- **World depth** (pixels 4 px clear of the hands): within one run, frames 2900 (off) and 2901 (on) are
  bit-identical on 87.0%, frames 2899 and 2901 (both on) on 86.9%. Across runs, fix-on against fix-on 71.8–73.4%,
  fix-on against fix-off 71.6–85.1%: the same as run-to-run noise.
- **Picture:** within one run, off-frame 2900 against its fix-on neighbours differs by 1.20 and 1.31 /255 mean per
  channel, the two fix-on neighbours by 2.05. Across runs, the two fix-on runs differ by 11.2–11.8 (they caught
  different moments), fix-on against fix-off by 2.5–12.2.
- **Cost:** `work` per frame in the held phase (1,900 frames, 3 runs each, alternating): 6.11 / 6.30 / 6.17 ms with
  the fix, 6.18 / 6.22 / 6.17 ms without it. No difference measured.

## 2026-11-15 — native batch 2 and pinned registers on the M5; main-thread waits and lock staging (#21, #42)

- **Native batch 2** (the M5, eight more native functions, quiet series, muted): −5.7% Whiterun idle, −4.8%
  run, −5.6% boss calm, lower in all six rounds; pan and combat phases within noise. ([#21-c23])
- **Pinned registers on the M5** (two rounds, Whiterun only): about −6% overall and in idle. Indicative only.
  ([#21-c24])
- **What the main thread waits for** (M1 `sample` captures): in the boss fight 12.5–13% of main-thread samples
  wait on DXVK's buffer lock (`LockBuffer` → `SynchronizeCsThread`), 11–13% on a per-frame guest wait at
  `0x6F3F00`. ([#42-c1])
- **Single-threaded D3D9 device: not safe.** Seven guest threads call D3D9 in the boss fight; the calling thread
  changed within a frame 730 times, including state setters. Closed (at most about 2%). ([#42-c2])
- **The waiting locks** are plain whole-buffer locks of WRITEONLY (not DYNAMIC) vertex buffers in buffer map
  mode. `LB_LOCK_STAGING=1` (dxvk-native) switches such a buffer to staging uploads after its first wait: waits
  among the top lock kinds 32k → 0. ([#42-c2], [#42-c3])

## 2026-11-16 — headset session (night of 15–16 Nov); lock staging, guest waits, threads (#42)

- **Headset**, immersive, 1920×1080, FOV 110, `LB_MAX_FPS=120`, 43 runs. combined-v6 (v5 plus the import cache
  with pinned registers and two native fixes) against v5, boss fight, interleaved: work 10.00 against 10.35 ms
  (−3%); Whiterun agrees. `LB_QOS=3` is worse (boss work 9.84 against 9.32 ms): dropped. Long tour of v6: boss
  fight 9.32 ms work (about 90 fps), Whiterun 7.3 and Riverwood 6.4 (60 fps capped). After about 2 h on battery
  runs were 7% slower at the same thermal state, then reached *serious*. Hole fill (`LB_IMMERSIVE_HOLES`) costs
  about 2.3 ms of compositor GPU per frame. ([#42-c4])
- **Lock staging settled on the M1** (8 pairs, order alternated): work −3.2% overall, −4.4% calm, −6.7% early,
  −2.6% late. The `LockBuffer` wait falls from 5.7–15% of main-thread samples to 0–1.1%; `dxvk-cs` is on-CPU
  16–27% either way, so the wait is removed, not moved. ([#42-c5])
- **The guest wait at `0x6F3F00`** is a per-frame join on the game's two AI worker threads, each 57–60% on-CPU
  and not saturated: 1–5% of wall time on average, about 10% at peaks. The six-thread tasklet pool is mostly
  idle. ([#42-c6])
- **One-hour soak with staging** (Whiterun): passes; work 4.45–4.74 ms after the first block, RSS 390–490 MB
  with no growth. ([#42-c7])
- **Function-wide x87 cache** (gen-fn1 against gen-fn0, boss fight, 6 pairs): −0.2%, no effect. ([#42-c7])
- **Guest CPU count** 4 against 8: no change in threads or timing (+0.6%); 2 is much slower. The cap of 4
  stays. ([#42-c7])
- **Havok threading:** `iNumThreads` only creates idle threads; forcing the multithreaded simulation faults at
  about frame 808 of the boss fight. Closed. ([#42-c8])

## 2026-11-16 (evening) — full stereo on the Macs: GPU cost, depth copy, render size, field of view (#42)

- **First game run of DXVK multiview** (M1): two views for the main scene (708 draws) and the R32F depth pass
  (524); mono for shadows (279), the 960×540 pass (175), the post chain and the interface. Eye 2 is real:
  12–34 px disparity at 1–5 m. Its capped GPU busy figures (+16% Riverwood, +29% boss fight) are **superseded by
  the correction below**. ([#42-c9])
- **Correction: capped GPU busy time is misleading on Apple GPUs.** With less work they clock down, so busy time
  barely moves: skipping the shadow passes or the R32F pass changed it by under 0.2 ms, while timestamp queries
  give those passes 2.45 and 1.68 ms. Uncapped (`LB_MAX_FPS=0`, and `d3d9.presentInterval = 0` in the file `DXVK_CONFIG_FILE` names), Riverwood: GPU
  busy 6.3 ms mono, 9.5 ms stereo (+50%), 8.1 ms stereo without the R32F pass. ([#42-c11])
- **`LB_DEPTH_COPY`** (M1): copies the main pass's depth into the R32F target instead of redrawing the scene;
  equal within 1e-4 on 90% of pixels. Uncapped GPU: stereo 9.47 → 8.32 ms (−12%), mono 6.33 → 5.95 ms; stereo
  now costs +31% over mono instead of +50%. On by default with multiview. The same day the headset target was
  set to 45 fps on the 90 Hz display, 22.2 ms per game frame. ([#42-c12])
- **M5 job 1, v7 (pinned registers, import cache) against v5:** −5 to −7% work in steady phases, −8 to −12% in
  combat. Staging on: −3% Whiterun idle and run, −4.8% boss calm, −9.9% boss early; Whiterun pan +3.2% (p95
  +10.6%; see job 10, 2026-11-17). Import cache on against off: within noise. ([#42-c10])
- **M5 job 2, stereo GPU cost:** uncapped busy +37% in Riverwood (2.93 → 4.01 ms) and +28% in the boss fight
  (3.87 → 4.95 ms); the capped figures (+85%, +34%) mix in clock changes. Uncapped frame time +11–24%. Skipping
  the doubled R32F pass removes about 0.7 ms, 60–67% of the stereo GPU overhead. Per-class GPU ms, capped (so
  inflated), mono → stereo: shadow 1.95 → 2.24, `refl` 0.53 → 0.63, main 2.19 → 5.11, depth 1.15 → 2.75,
  fp 0.14 → 0.33, fx 0.84 → 1.81, post 0.60 → 0.95, ui 0.26 → 0.53. ([#42-c13])
- **Eye views, stage 1** (M1): working with synthetic test eyes. A taller game window (stereo, depth copy,
  uncapped): 1280×896 at FOV 77.3 +9% GPU, 1280×1024 at FOV 93.7 +10% GPU and up to +8% work. ([#42-c14]; its
  checks were redone in [#42-c16])
- **M5 job 3, one-hour soak of v7 with staging:** clean; work 3.78 → 3.84 → 3.77 ms; RSS flat at about 1.0 GB;
  the four gameplay hitches over 250 ms are all in Present. ([#42-c15])
- **Correction, HUD depth** (M1): since the HUD moved to 2 m, a scratch quad drawn into the back buffer earlier
  in the frame was taken as the final image, so each eye's whole picture moved by the HUD's offset (infinity at
  2 m). Fixed in 4f967b29: distant mountains 1 px apart, compass 24 px. The eye-views checks above searched only
  small shifts; redone with a full fit, they hold. ([#42-c16])
- **M5 job 4, visionOS simulator smoke of v7:** immersive gameplay passes; an empty grey window floats in front
  of the picture. ([#42-c17])
- **Lock staging in Whiterun** (M1, 5 pairs): idle −2.1%, run −0.8%, pan +0.5% (noise), so no pan regression. 73
  buffers switch; the largest is 94 KB, 1.4 MB in all. ([#42-c18])
- **M5 job 5, render size** (uncapped): stereo with the copy fits 22.2 ms at every size up to 1920×1080 on the
  M5; the worst phase (boss late at 1920×1080) is 11.35 ms mean, 15.40 ms p95. The copy saves 0.45–0.56 ms of GPU
  in Riverwood and 0.30–0.47 ms in the boss fight. Stereo's frame-time overhead in Riverwood grows from +9% at
  720p to +38% at 1080p. ([#42-c19])
- **M5 job 6:** with staging on, capped, boss-fight work does not rise from mono to stereo (within ±3.5%).
  ([#42-c20])

## 2026-11-17 — shadows, soaks, field of view, sharper render, simulator (#42)

- **Half-rate shadows and 960×540 pass: not worth doing.** Upper bound by skipping each every frame (M1, stereo
  with the copy, uncapped, 1280×720): shadow pass −4% GPU in Riverwood, −1% in the boss fight; the 960×540 pass
  −3% in Riverwood, noise in the boss fight; work unchanged. ([#42-c21])
- **M5 job 7, one-hour stereo soak** (multiview, present, copy, 1280×720, capped): clean, 0 `mvk-error` lines,
  work 3.87 → 3.81 ms, RSS flat at 980–1,137 MB. Six gameplay hitches over 250 ms, four of them in Present.
  ([#42-c22])
- **M5 job 8, `bDeferredShadows=0` under stereo:** no measurable or visible change. ([#42-c23])
- **No screen-space mask target in the bench settings** (M1): a Riverwood trace shows the shadow maps, the
  960×540 pass, main, depth, effects and post, and draw counts per class are the same with `bDeferredShadows=0`
  in either INI or neither. Read at the time as shadows applied in the main pass from world positions; see
  [Pass classes](#pass-classes). ([#42-c24])
- **M5 job 9, field of view** (stereo with the copy, uncapped): 1280×896 at FOV 77.3 +10–11% GPU; 1280×1024 at
  FOV 93.7 +12% in Riverwood and +17% in the boss fight, with combat game work +13–17%. Worst phase 8.31 ms mean.
  ([#42-c25])
- **M5 job 10, staging in Whiterun with 120 s cool-downs:** idle −3.5%, run −3.4%, pan +0.5% on the mean; pan
  p95 +5.3% in all five pairs (4.33 → 4.58 ms). The earlier pan regression was mostly heat. ([#42-c26])
- **Eye-views soak** (M1, one hour, asymmetric test eyes, synthetic head sweep, `LB_EYE_LATE=1`): clean; late
  eyes active throughout, turns up to 2.4°; 13 stalls over 250 ms, 3 in loading, the rest mostly in Present on
  the swapping M1. ([#42-c27])
- **M5 job 12, 1600×1280 against 1280×1024 at FOV 93.7** (stereo, uncapped): frame time +34% where the GPU
  dominates, +2 to +15% in combat; GPU busy +34% in Riverwood, +25% in the boss fight. Worst phase 8.87 ms mean,
  11.68 ms p95. ([#42-c28])
- **M5 job 13, visionOS simulator:** stereo aborts because the simulator's MoltenVK has no layered attachments
  (mono fallback later in #63); mono immersive passes; an `LB_WINDOW` off the window's aspect was refused at
  launch, since fixed. ([#42-c29], [#42-c30])

## 2026-11-18 — first headset contact with live stereo; pipelines compiled at draw (#42)

- **Launch check** (`riverwood-walk-avp`, stereo, 1280×720, `LB_FOV=65`): live multiview runs on the device,
  0 `mvk-error` lines, idle 45.0 fps, capped GPU busy 7.96 ms. Eye tangents (l r t b): left 1.732 1.000 1.000
  1.192, right mirrored, eyes 66 mm apart (about 105° × 95° per eye). At FOV 65 the eye views were clipped to a
  77° × 47° window in black. `LB_EYE_LATE` never engaged on the device; the compositor corrected 2.0–11.6° on
  average. ([#42-c34])
- **Pipelines at draw time:** in a one-hour Mac stereo soak (dxvk-native #5), 630 graphics pipelines were
  compiled at draw and 0 ahead; 20 of the 21 in-world stalls over 250 ms coincide with them. Cause open (plan
  item 5). ([#42-c35])

## 2026-11-19 — headset session: live stereo at the full field of view (#42)

- **What works:** plain multiview stereo (no eye views) with head tracking; `LB_FOV=119.8` at 1600×1100 covers
  both eyes, and `LB_IMMERSIVE_REFINE=4` removes the depth mesh's shards at foliage edges. The compositor takes
  3.4–4.2 ms per 90 Hz refresh, every refresh is presented, and the game holds 45 fps (Riverwood).
- **Head steering** trailed the head by up to 12.5° in pitch, and the vertical-inversion detector flipped 5
  times in 5 minutes; the compositor corrected 4–11° on average while looking around. #65 fixes both (Mac sweep:
  5.4° / 8.8° → 2.2° / 3.8°, mean / max).
- **Eye views break shadows on the headset:** a tilted plane about a foot from the face in one eye, swimming
  near their objects in the other; correct without eye views. The reading recorded then was shadows rebuilt from
  depth with the game camera's projection; plan item 3 tests another explanation. Eye views stay off.
- **The reticle doubles when panning quickly** (the HUD is reprojected with the scene's depth); #66.
- **Correction:** `LB_SHOT`'s per-layer back-buffer capture returns the same picture for both layers on the
  headset, while depth layers are right; a fix based on "identical eyes" made things worse and was reverted.
  ([#42-c37])
- **Budget figures from the play log** (Riverwood, capped, steady windows; re-parsed with #68's `bench.py parse`,
  the compile counts also in #69): DXVK GPU busy 12.7–14.4 ms per frame (57–65%), game GPU latency mean 15.2 ms,
  compositor 3.19–4.17 ms per refresh in these windows; 160 pipelines compiled at draw (906 ms in all, longest
  200.7 ms) and 1,118 ahead, from a state cache of 3,012 entries.

## 2026-11-21 — GPU attribution in stereo (the M5; plan item 6)

- **Setup:** main 50f0db9d, pinned registers, multiview stereo 1600×1100, `LB_FOV=119.8`, uncapped
  (`LB_MAX_FPS=0`), `LB_PASSES=1 LB_PASSES_GPU=1`; three rotating rounds of Riverwood and the boss fight, with
  warm-ups. Riverwood still runs at 120 fps, held by the macOS compositor (present mode is already IMMEDIATE),
  with the GPU 74% busy, so its numbers are not fully uncapped; the boss fight runs at about 100 fps.
- **GPU ms per frame by class** (Riverwood / boss early / boss late): main 2.68 / 3.08 / 3.43; fx 1.26 / 2.40 /
  2.11; shadow 0.87 / 1.74 / 2.28; post 0.81 / 0.79 / 0.82; mask (`refl`) 0.54 / 0.57 / 0.60; depth 0.46 / 0.44 /
  0.45; fp 0.07 / 0.09 / 0.09; total 6.70 / 9.10 / 9.78. Shadows and effects grow most in combat.
- **One-switch candidates:**
  - `bFloatPointRenderTarget=0` (8-bit main target, confirmed in the log): no saving; total +0.03 / +0.46 /
    +0.55 ms. The classifier then files the main scene under another class, so only totals compare.
  - `d3d9.floatEmulation = False`: within noise (−0.02 / −0.29 / +0.02 ms; paired boss differences −0.79 to
    +0.76 ms).
  - Depth copy route: no switch to try. The depth class (its draws already skipped by the copy) costs 0.44–0.46 ms
    everywhere, about 7% of Riverwood's GPU frame; that is the most a direct copy could save.
- **Render passes:** DXVK stores every attachment. Riverwood has 36 passes per frame, 21 of which load the full
  two-layer targets; the boss fight has 119, 104 of which load them. The main scene is split into 12 (Riverwood)
  to 40 (boss) passes in a row on the same RGBA16F and D32S8 two-layer targets, each loading and storing both;
  shadow passes (55 in a row in the boss fight) keep the main two-layer depth bound and load and store it over the
  shadow map's area; depth-only two-layer passes load and store the depth. Only the final one-layer composite uses
  DONTCARE. Without the GPU timers the splits remain: Riverwood keeps the same 36 passes; the boss fight has 83
  (runs of 27 shadow passes and 11 and 10 main passes on the same attachments) against 119 with timers (runs of
  55, 20 and 19; the fight differs between runs, so not an exact pair). The splits are the game's or DXVK's;
  the timers roughly double them in the boss fight.
- **Verdict:** neither format switch is worth taking. The candidate left is fewer pass breaks and fewer
  loads and stores of the two-layer targets. One Metal frame capture of the Riverwood walk was taken and kept locally.

## 2026-11-21 — the three LLVM passes pinned registers turn off (the M5; plan item 10b)

- **Setup:** main 50f0db9d without pinned registers, built twice (the three pass-disabling flags on and off);
  1280×720 mono, uncapped, six rounds in alternating order, Riverwood and the boss fight.
- **Game work, flags on minus off** (mean of 6 pairs, sd): Riverwood idle +0.018 ms (0.030), +0.5%; Riverwood run
  +0.010 ms (0.027), +0.3%; boss early −0.205 ms (0.593); boss late +0.023 ms (0.665). The boss pairs (standard
  error about 0.25 ms) cannot resolve an effect this small; Riverwood is the clean measure.
- **Verdict:** turning the passes off costs about 0.3–0.5% of game work. A compiler fixed so they could stay on
  would give back at most that, not enough to carry an LLVM patch for speed.

## 2026-11-21 — cost of the per-eye mask and post targets (the M5; #71, #72)

- **Setup:** #72 (on #71) with dxvk-native #9; stereo 1600×1100, `LB_FOV=119.8`, eye views and late eyes with
  test eyes, uncapped, `LB_PASSES_GPU=1`; `LB_STEREO_MASK=1 LB_STEREO_POST=1` (what the default does here)
  against `0 0`, three pairs in alternating order, Riverwood and the boss fight. Late eyes do not apply on the Mac
  (no head pose).
- **GPU ms, on minus off** (Riverwood idle / run / boss early / boss late): mask +0.31 / +0.27 / +0.43 / +0.47 (the
  mono pass is 0.43–0.56, so per eye it costs about 1.7× that); post +0.11 / +0.10 / +0.18 / +0.19. Both move
  the same way in every pair. Totals are not clean (main falls 0.25–0.44 ms in Riverwood in the same runs; one
  boss pair is +4.1).
- **Boss-fight frame times:** p95 is 15–25 ms in all three on runs against 9.5–10.5 off (means +1.9 / +1.2 ms);
  Riverwood stays at 120 fps. Split runs (three rounds each, early / late p95): both off 10.3 / 10.7, mask only
  15.0 / 15.3, post only 19.1 / 17.6, both 15.4 / 15.9. Either switch alone causes it; the post targets the game
  makes mid-fight (layered as they appear) are not needed for it, and at-draw compiles are the same in every arm
  (27–157, longest 3–6 ms). Work time stays flat while Present time rises from 0.10 to 0.74–1.00 ms, with slow
  frames every third frame. Reading, not yet checked: uncapped at about 100 fps the GPU frame is already
  9.3–9.8 ms, and the extra 0.4–0.6 ms puts the GPU at its limit, so frames wait in Present.
- **Capped at 45 fps** (the headset's rate; boss fight, three rotating rounds): the gap disappears. p95 23.94 /
  23.95 ms on against 23.88 / 23.87 off, mean 22.3 in both; frames over 33 ms 4 / 0 / 4 against 4 / 2 / 1; Present
  0.05 ms in both. GPU ms, on minus off: mask +0.71 / +0.63, post +0.17 / +0.17. Capped GPU times are about twice the
  uncapped ones (total 17.4 against 9.3 ms), consistent with a lower GPU clock under the cap (not measured), so
  they don't compare with uncapped figures. **Verdict:** the uncapped rise was GPU saturation, not a fault in
  #71 or #72; their cost is GPU time (0.4–0.6 ms uncapped).

## 2026-11-21 — shader bytecode cache (the M5; #69)

- **Setup:** #69 with its DXVK change; the boss fight, stereo 1600×1100, `LB_PIPE_LOG`, hitches over 40 ms.
  Cache on against `DXVK_SHADER_BYTECODE_CACHE=0`: three cold launches each (state cache and bytecode cache
  wiped), then three warm launches, alternating.
- **Pipelines compiled at draw** (count; total ms; longest ms): cold on 689 / 718 / 681, 588 / 1262 / 651 ms,
  3.6 / 170 / 69; cold off 713 / 704 / 684, 1326 / 652 / 703 ms, 148 / 50 / 113; warm on 17 / 63 / 20, 10 / 72 /
  22 ms, 1.2 / 2.7 / 5.4 (679–755 compiled ahead); warm off 267 / 214 / 198, 304 / 263 / 250 ms, 4.3 / 4.0 / 3.7
  (493–588 ahead). The cached shaders are created at startup in 56–61 ms (613–641 shaders).
- **Hitches over 40 ms in play:** cold on 1 / 2 / 1, off 2 / 1 / 1; warm on 0 / 0 / 13, off 0 / 1 / 0. The 13 are one
  cluster in one warm run (up to 136 ms) with the game thread waiting on DXVK's command-stream thread and only 4
  small compiles nearby: not compile hitches; cause not found.
- **Verdict:** warm launches compile 4–15× fewer pipelines at draw; cold launches are unchanged, as expected.

## 2026-11-21 — more rounds on the GPU candidates (the M5; plan item 6)

- Same setup as the GPU attribution entry, more rotating rounds (12 boss fight, 9 Riverwood) of base against
  `d3d9.floatEmulation = False` and `LB_DEPTH_COPY=0`.
- `floatEmulation = False`: no effect. `LB_DEPTH_COPY=0` (the game's own R32F depth redraw) is worse: the depth
  class costs 0.46–0.74 ms more, and the boss fight's p95 rises 6–8 ms. The depth copy stays on.

## 2026-11-27 — pipe logs, render-pass switches, pixel share, rate map, storm (the M1 and the M5; #42)

- **Pipe log, cold cache** (M1, `boss-fight-mac`, uncapped, Mac build of main 50f0db9d with #69 #70 #71 #72 #74 #76
  #80 and dxvk-native #8 #9 #10 #11 #13): 551 pipelines compiled at draw, 5.7 s in all, median 1.7 ms, max 477 ms;
  43 over 22.2 ms. 99.4% of the time is inside the Vulkan pipeline creation call; MoltenVK's sub-stages read 0 in
  this build, so that time is not split. ([#42-c38])
- **Pipe log, warm cache** (M1, `riverwood-walk-mac` on the 550 entries the cold run wrote): 549 compiled ahead in
  1.37 s; 73 at draw, 2.5 s in all, max 468 ms. Of the 73, 44 are new shader pairs, 28 differ from a cached entry
  in a few fields (cull mode alone in 11; stencil, depth bias, depth write and blend factors in 11 more) and 1 is
  an exact match. Inferred, not checked: with cull mode, depth write and stencil dynamic, about 16 of the 73 would
  be cache hits. ([#42-c40])
- **#80's render-pass switches with eye views** (M5, live stereo 1600×1100, eye views with test eyes, 8 rounds,
  GPU ms per frame against base, uncapped; Riverwood idle / run / boss early / boss late): `LB_RP_UPLOAD=1`
  −0.28 / −0.26 / −0.72 / −0.68; `LB_RP_SHADOW_DS=1` −0.12 / −0.11 / −0.43 / −0.17; both −0.39 / −0.38 / −0.81 /
  −0.62. Riverwood sd 0.02–0.03, boss 0.5–0.9. Passes per frame with both: Riverwood 36 → 26, boss 82 → 27.
  Capped at 45, frame time does not change. ([#42-c44], [#42-c46])
- **Pixel share** (M5, the same stereo setup, 1600×1100 against 1132×778, half the pixels, 6 rounds): the boss
  fight's GPU time is 23–31% pixel-bound in combat and 39–41% calm. ([#42-c45])
- **Rate map** (the old foveated-render branch with its MoltenVK patch, mono 1600×1100 at `LB_FOV=119.8`, 0.43 of
  the pixels through the map, 6 rounds): GPU −0.11 / +0.19 / −0.02 ms (calm / early / late), no measurable saving.
  The rate-map route is closed. ([#42-c45])
- **The storm** (`boss-fight-clear-mac`, #79, against the stormy boss fight, 8 rounds): GPU −0.06 / −0.09 / +0.12
  ms, within noise; it costs nothing measurable. ([#42-c46])
- **dxvk-native #16 (`LB_RP_ENDS`):** without #80's switches most same-target pass splits come from buffer copies
  (38 per frame in the boss fight); with both, under one per frame remains. **dxvk-native #15
  (`LB_DEPTH_COPY_FB`)**, on top of both switches: depth class 0.43 → 0.20 ms, GPU total −0.09 to −0.31 ms, shots
  equal to the buffer copy's within run-to-run noise. ([#42-c46])
- **A candidate headset stack** (both #80 switches, `Imagespace:bDoDepthOfField=0`, `Display:fShadowDistance=1000`,
  6 rounds): GPU −1.16 / −1.15 ms in Riverwood, −1.47 / −1.85 / −2.26 ms in the boss fight (calm / early / late),
  about −20%; capped at 45, frame time equal. The two INI keys change the picture. ([#42-c46])

## 2026-11-28 — headset session, unattended: stereo boss fights, compositor arms, warm relaunch (#42)

- **Setup:** the session called `fresh-eyes-1` on #42, in two parts. The headset was on wall power and kept
  awake but not worn, so these are timings and log lines only: nothing here is a judgement of the picture or of
  comfort. A staged build, not main: skyrim-apple branch `headset/fresh-eyes-1` at fc678e26 with dxvk-native
  8ab830c7. By its run sheet (`docs/handoff/fresh-eyes-1-session.md` on that branch) that is the morning's main
  (with #83, #84 and #87) plus the then-unmerged #66, #85, #69, #74, #71, #72, #75 and #76 and dxvk-native #7 to
  #11. Settings: live stereo at 1600×1100 with eye views and late eyes, no `LB_FOV`, `LB_IMMERSIVE_REFINE=4`,
  `LB_HUD_LAYER=1`, capped at 45 fps, plus `LB_FRAMETIMES`, `LB_IMMERSIVE_PASS_TIME` and `LB_PIPE_LOG`.
  ([#42-c47])
- **Launch check** (first launch after install, `riverwood-walk-avp`): drawable 1888×1792 colour and depth, 2
  views; foveation off; HUD layer on; comfort INI defaults 3 of 3 added. Idle and run phases at 45 fps (p95
  22.3 ms). 200 pipelines compiled at draw. Compositor, first lines: 3.78 ms of GPU per refresh (p95 4.25).
  ([#42-c47])
- **Boss fight, three runs** (`boss-fight-avp`; fps, mean frame ms, work mean / p95 ms; GPU busy is under the
  cap, so not a cost measure; [#42-c47], [#42-c48]):

  | Run | Calm | Early combat | Late combat | Compiled at draw | GPU busy | Thermal |
  |---|---|---|---|---|---|---|
  | 1, cold cache (first launch) | 45.0 fps | 24.7 fps, 40.5 ms (p95 45.5), work 24.9 / 42.7 | 34.4 fps, 29.1 ms (p95 39.1), work 13.7 / 29.4 | 404 (43.0 s; 177 over 50 ms) | 59.7%, 15.6 ms | → serious |
  | 2, warm caches (relaunch, 5 min cool-down) | 45.0 fps | 34.2 fps, 29.3 ms (p95 37.4), work 17.3 / 32.5 | 28.8 fps, 34.7 ms, work 23.9 / 14.1 | 109 (15.6 s; 49 over 50 ms) | 62.5%, 15.1 ms | nominal → serious |
  | 3, as 2 with `LB_PIPE_LOG=2` (5 min cool-down) | not reported | 28.8 fps, 34.7 ms, work 22.9 / 37.3 | 39.4 fps, 25.4 ms, work 15.2 / 27.1 | 130 (8.5 s) | 63.6% | nominal → serious |

  Run 2's late mean is almost all three consecutive frames (8023–8025: 3.0, 4.2 and 5.3 s); without them its
  late p95 is 26 ms. Run 3's worst frames are 6671–6673: 1.0, 0.5 and 6.1 s.
- **The freezes are pipelines compiled at draw.** Run 2: 62 at-draw compiles between frames 8022 and 8025,
  10.9 s in all; each one's nearest cached entry differs in `viewMask 0->3` and in the stereo sampler-layer bits
  of spec constant 12. Run 2 recorded them, and in run 3 the same frames peak at 50 ms. Run 3 froze earlier
  instead: 39 at-draw compiles at frames 6668–6674, 6.6 s in all, 37 of them differing only in `viewMask 0->3`
  plus `sc12.depthFilter`, over 10 vertex and 24 pixel shaders (15 of the pixel shaders new in that run). The
  cache pulled after run 1 holds 3,500 entries, 983 with view mask 3, so stereo entries are written. Reading
  (inferred there): each run reaches some combat draws in stereo for the first time and their stereo variants
  compile at draw; the cache converges run by run. ([#42-c48])
- **Warm relaunch** (Riverwood): the bytecode cache created 608 shaders in 91 ms, and 12 pipelines compiled at
  draw against 200 on the first launch. The compiled shaders survive a relaunch on the headset. ([#42-c47])
- **Compositor arms** (Riverwood, standing about 58 s each, the last one walking; compositor GPU ms per refresh,
  mean (p95), and the rate presented; b is `LB_IMMERSIVE_REFINE=2 LB_IMMERSIVE_REFINE_EXIT=0.25
  LB_IMMERSIVE_SEED=1`): a, base, 3.39 (4.48), 90 Hz; b 3.22 (3.71), 45 Hz; c, b with `LB_IMMERSIVE_GRID=161x91`,
  2.35 (3.20), 90 Hz; d, b with `LB_FRAME_REPEAT=1`, 3.17 (3.69), each frame shown for 2 refreshes, frames
  22.2 ms apart; e, b with `LB_IMMERSIVE_MOTION=1`, walking, 2.71 (3.70), 90 Hz. The game held 45 fps in every
  arm. Arm b again for 2 minutes: 3.1–3.5 ms and 44–45 Hz presented on every 5 s line, so the 45 Hz is steady;
  c and e contain b's settings and present at 90 Hz. Unexplained. One reading offered and not shown: b's vertex
  time makes it miss the 90 Hz deadline, and c's coarse grid (vertex 0.31 ms) avoids that. The vertex and
  fragment times given for arm b differ between the two comments, so they are not copied here. ([#42-c47],
  [#42-c48])
- **Verdict:** combat does not hold 45 fps in these runs: early combat is 24.7–34.2 fps, with main-thread work
  of 17.3–24.9 ms mean (p95 32.5–42.7) against 22.2 ms for the whole frame. None is a clean combat figure:
  every run reached thermal state *serious*, and at-draw compiles took 43.0, 15.6 and 8.5 s of the runs. The
  three-arm budget session (plan item 1) has still not been run. Still to do with a wearer: the looks for arms
  a–e, the play probe (with the per-eye shadow check) and the HUD's placement. ([#42-c47])

## 2026-11-28 — the visible-area mask's upper bound; sun shadows per eye (the M5; #91, #92)

- **`LB_SCISSOR_BOUND`, without eye views** (#91 at 87c6b85 on main, dxvk 54615f95; boss fight, uncapped, live
  stereo, `LB_FOV=119.8`, symmetric frustum, 6 alternating rounds; GPU ms per frame, off → `0.55`, a 45% cut):
  calm 6.159 → 5.358 (−0.80 ± 0.03, 13.0%), early 8.409 → 6.900 (−1.51 ± 0.78, 17.9%), late 8.821 → 7.724
  (−1.10 ± 1.02, 12.4%). Above the 8% bar the plan set, as an upper bound and without #80's switches.
  ([#91-c1])
- **The same on top of eye views** (eye views and both #80 switches in both arms, dxvk 74341dfe, 6 rounds; off →
  `0.785`, a 21.5% cut, about the lens corners outside an inscribed ellipse, if the visible shape is close to
  one, which is not known): calm 6.230 → 5.894 (−0.34 ± 0.03, 5.4%), early 7.603 → 7.323 (−0.28 ± 0.51, 3.7%),
  late 8.257 → 7.755 (−0.50 ± 0.49, 6.1%). **Verdict:** about 5% in combat as an upper bound; a real mask culls
  later than a scissor and pays for its own draw, so it would save less. Not worth building on top of eye views.
  #91 was closed unmerged (its branch is kept), and plan item 8 is closed. ([#91-c1], [#91-c2])
- **Sun shadows on the RESZ path** (`LB_SKIP_SCENE_DEPTH=1`, #89 with dxvk-native #14; live stereo, no eye
  views, third-person Riverwood walk; pixels more than 8 levels off against the default path, three frames,
  left / right): 7.66–9.19% / 9.08–10.12% at eye separation 2.24 against 2.7–5.0% between two default runs; at
  separation 0 it falls to the noise. That path draws the shadows with one full-screen quad that rebuilds
  positions from each eye's depth with the game's single camera. dxvk-native #17 corrects it per view.
  ([#92-c3])
- **Both paths against a per-eye-correct reference** (the default path with `iShadowMaskQuarter=4`, whose mask
  is drawn per eye; clip-shift stereo, separation 2.24; left / right): the RESZ path with dxvk-native #17
  5.8–11.4% in both eyes alike, against 3.9–9.3% noise; the plain default path 6.2–11.3% left and 12.0–13.7%
  right, near-weighted. So without eye views the default path's one-layer mask, drawn with the left eye's
  camera, misplaces the right eye's sun shadows. ([#92-c4])
- **With eye views** (the per-view matrices the headset uses): with #71 the default path logs `stereo: shadow
  mask 1200x825 and its depth-stencil now drawn per eye (two layers)` and matched the reference within noise in
  both eyes; so did the RESZ path with dxvk-native #17. `iShadowMaskQuarter=4` is then not needed. Measured on
  the M5; not yet looked at on the headset. ([#92-c5])

<!-- Issue comments cited above -->
[#21-c2]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6869056184
[#21-c3]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6869156538
[#21-c4]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6869195166
[#21-c5]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6869223765
[#21-c7]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6869855993
[#21-c10]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6873484523
[#21-c11]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6873636463
[#21-c14]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6874054924
[#21-c15]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6875243870
[#21-c16]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6877090410
[#21-c17]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6881548178
[#21-c18]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6883404112
[#21-c19]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6884162806
[#21-c20]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6885866269
[#21-c23]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6890861447
[#21-c24]: https://github.com/twcclegg/skyrim-apple/issues/21#issuecomment-6896743541
[#42-c1]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6906272873
[#42-c2]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6906385328
[#42-c3]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6906587027
[#42-c4]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6912103883
[#42-c5]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6913783287
[#42-c6]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6914002955
[#42-c7]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6917336367
[#42-c8]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6933259615
[#42-c9]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6934735632
[#42-c10]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6936368633
[#42-c11]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6936781836
[#42-c12]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6937153115
[#42-c13]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6937436734
[#42-c14]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6938214790
[#42-c15]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6938517223
[#42-c16]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6938701829
[#42-c17]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6938816284
[#42-c18]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6939362077
[#42-c19]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6939759392
[#42-c20]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6940013813
[#42-c21]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6940190594
[#42-c22]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6941075032
[#42-c23]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6941279451
[#42-c24]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6941364148
[#42-c25]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6941480946
[#42-c26]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6942112816
[#42-c27]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6943377332
[#42-c28]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6950657851
[#42-c29]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6950975791
[#42-c30]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6951172309
[#42-c33]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6986896471
[#42-c34]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6989573599
[#42-c35]: https://github.com/twcclegg/skyrim-apple/issues/42#issuecomment-6989705482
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
