# Headset session "fresh-eyes-2": the parts that need a wearer

About 45 minutes **worn**, on a 60 W or larger adapter. fresh-eyes-1 ran unattended on 28 Nov, so only its timing
and log steps happened (results on #42). Everything below needs someone looking. Stop at once if anything is
unpleasant.

## Build

`fe2-057687ea`, staged on the M1 (`~/SkyrimAVP/engines/fe2-057687ea`), installed when the sitting starts.

- skyrim-apple `headset/fresh-eyes-2` = 057687ea: main after the 28 Nov merge round (0eb806e, which has #66 and
  #85, the flat HUD layer and its scale) plus the open pull requests this sitting is for: #71 and #72 (the sun
  shadows, bloom and distance blur drawn per eye), #75 and #76 (the combat blur and the screen blood in stereo),
  #65 (head steering, Invert Y read from the game's settings), #69 and #74 (shader cache at startup, pipeline
  misses; nothing to look at, see the unattended list).
- dxvk-native `headset/fresh-eyes-2` = 9b677060: a4797afd plus #9, #8, #10 and #11.
- Left out: #64, #73, dxvk-native #12.
- Checked on the Mac before staging: Release build, visionOS engine and signed app; Riverwood in stereo (the
  right eye scores 2.19 and 1.61 against its reference, about 15 on main); the boss fight; #65's sweeps at 45 fps
  with Invert Y off and on, mouse and stick. Not run on the Mac: the HUD layer together with #72's per-eye
  bloom (step 3.1 covers it).

If fe2 can't be installed, use fe1 (`fe1-fc678e26`) as installed, with its known issues: menu models may draw
without depth, keep **Invert Y off**, and skip steps 3.12 to 3.14.

## Before wearing (about 10 minutes, nobody wearing it)

The seed caches from the M5 (seed v2, recorded on this build: 1,037 state-cache entries, 706 shaders) go in
`Documents/SkyrimNative/seed` on the device, with Thomas's OK. This is the first launch with a seed in place and
the first with #69's startup shader creation next to it, so the first launch compiles every pipeline in the
merged cache. Do that launch before the sitting, not during it:

1. Copy the headset's own `Skyrim.dxvk-cache` and `Skyrim.dxso-cache` out of the saves folder first, to the M1
   only (they are game-derived: never in a repository or a post). The merge writes into them and has only been
   run on test files.
2. Install fe2, put the seed in place, launch with `LB_PIPE_LOG=2`, load Riverwood and leave it standing.
3. In the log: one `native: seed: <n> of <m> entries from <seed> added to <cache> (now <k>)` line per seed file,
   then DXVK's last `pipe cache drained: … ms after start` line. Note that time and the thermal state. Remove
   `LB_PIPE_LOG` again for the sitting.
4. Quit, and let the headset cool before the sitting.

If a seed line says a file was skipped, or the launch misbehaves, put the copied caches back and run the sitting
with `LB_SEED=0`. Say in the results which way it went: freezes in step 3 mean something different with a seed
than without.

Base settings: the play preset now on the device (IMMERSIVE_HEAD, EYE_UNITS 2.24, MULTIVIEW, PRESENT, EYE_VIEWS,
EYE_LATE, MAX_FPS 45, WINDOW 1600x1100, REFINE 4, HUD_LAYER 1) plus `LB_FRAMETIMES=1` for the log. Remove
`LB_FRAMETIMES` after the session.

## Order

1. **Launch check (1 min).** Riverwood, stand still. Note: does the world sit still and at the right size?
2. **Compositor looks (8 min, about 90 s each).** Stand by the well; look at fence posts and grass against the
   hills; turn the head slowly left and right. One sentence each:
   - a. Base.
   - c. `LB_IMMERSIVE_REFINE=2 LB_IMMERSIVE_REFINE_EXIT=0.25 LB_IMMERSIVE_SEED=1 LB_IMMERSIVE_GRID=161x91`.
     Look hardest at thin posts, branches and grass edges: any outline wobble or tearing against a?
     (Unattended it cut the compositor's vertex work from 1.18 to 0.31 ms and held 90 Hz.)
   - d. c plus `LB_FRAME_REPEAT=1`. The log must say `each frame shown for 2 refreshes`. Do near objects double
     when you turn? Does the HUD
     swim? Any lag you can feel?
   - e. c plus `LB_IMMERSIVE_MOTION=1`, walking forward and strafing. Smoother or worse than c?
   - Skip arm b (c without the grid): unattended it presented at 45 Hz steadily, so it would judder.
3. **Play probe (20 min, best arm from step 2).** One line each.
   1. HUD: can you read the compass, the health bar and a subtitle without strain? Where do they sit? Is there
      glow or haze over the HUD, or is any of it missing?
   2. Open the inventory, the map, a book and a lock. Readable? Comfortable? Do 3D items look right? **In each,
      is the world behind the menu still there and still in depth?** (#75: if the whole picture goes flat, jumps
      onto the HUD's plane or vanishes in one of them, say which menu.)
   3. Talk to one NPC, trade with one and loot one container: the same question in each. Does the view flicker
      going through a door?
   4. Turn with the stick for 30 seconds, then walk and strafe. Any queasiness? (#65) Look up, down and quickly
      to each side: does the view follow your head without lagging or overshooting? Does it ever drift or run
      off up or down on its own?
   5. Toggle third person and turn your head. Stop at once if it is unpleasant.
   6. Shoot a bow at a far target. Is the crosshair doubled?
   7. Sound: stand by running water and turn your head 90°. Where does the sound come from?
   8. Press the Digital Crown once: the game should pause and the launcher show **Return to Immersive**. Press it:
      does the game come back and resume? Then hold the Crown to recenter.
   9. Look down at your hands and the controller. Press each button while looking around. Any rumble?
   10. Take the headset off for 30 seconds and put it back on.
   11. **Shadows (#71, #92, 1 min):** in sunlight, look at the leaf shadows on the ground a few steps ahead. Close
       one eye, then the other. Does a patch move against a stone or tuft next to it? With both eyes open, painted
       on the ground or floating? (This build draws the shadow mask for each eye. On the Mac that puts the right
       eye's shadows in the right places; without it they are the left eye's.)
   12. **Glare and distance blur (#72, 1 min):** look at near trees against the bright sky, then at the far hills.
       Close one eye, then the other. Is there a faint second copy of a tree, or sky showing through a trunk, in
       either eye? With both open, does the glow sit on the things it belongs to? (Without #72 the right eye gets
       the left eye's glow and blur, shifted.)
       Only if there is time, relaunch with `LB_STEREO_MASK=0 LB_STEREO_POST=0` and repeat 11 and 12: that is main
       today. One sentence on the difference.
   13. **Combat (#75, #76, #65, 4 min):** fight something on the road out of Riverwood.
       - When the picture blurs (a hit taken, a power attack), does the world stay in depth, or does the whole
         picture shift, double or go flat for that moment?
       - Take damage until blood shows on the screen. Where does it sit: at the HUD's distance, or huge and right
         in front of your eyes? Does it double?
       - If a kill move plays (the camera leaves your head), tilt your head well up or down during it. When
         control comes back, does the view go where you look at once, or run the wrong way first? Kill moves are
         random (the last enemy of a fight, mostly melee); if none plays, say so and move on.
   14. **Invert Y (#65, 1 min):** only if you play with it on. Turn it on in the game's settings, close the menu,
       look up and down. Does the view follow at once? If the game hasn't saved the setting yet, the view may run
       to the top or bottom for a couple of seconds before it corrects itself: say if it does, and stop if it is
       unpleasant. Turn it back as you prefer.
4. **One HUD screenshot** in Riverwood (top button + Digital Crown). Keep it private; describe where the compass
   and bars sit, for #85.

## What each step decides

| Step | Decides |
|---|---|
| 2c | Whether the coarse grid can become the default (saves about 0.9 ms of compositor work per refresh) |
| 2d | Whether frame repeat is usable: half the compositor cost per game frame, less power |
| 2e | Whether movement extrapolation is worth finishing |
| 3 | The comfort and menu work (snap turn, cameras, menus, audio mode, recenter) |
| 3.2, 3.3 | Whether #75 is safe in the menus no test scenario opens (map, dialogue, barter, lock) |
| 3.4, 3.13, 3.14 | Whether #65 merges |
| 3.11, 3.12 | Whether #71 and #72 merge, and whether #92 needs anything more |
| 3.13 | Whether #75 and #76 merge |
| 4 | #85's HUD placement |

## Unattended, any time (no wearer)

These need only the device on power, cool and kept awake, with Thomas's OK to use it:
- The boss fight again on a cache that has seen it (the 12 s freeze at frame 8023 was a first sight of about 60
  stereo pipelines).
- #69 and #74 (in this build): the same scripted run twice with `LB_PIPE_LOG=2 LB_HITCH_MS=40`, a cold launch
  then a warm one. Read the warm launch's `pipe compiled at draw` count, its `pipe miss:` kinds, the
  `pipe cache drained` frame and the frames over 40 ms; and the app's memory after the replay.
- #71's cost: the GPU time of a Riverwood run with and without `LB_STEREO_MASK=0` (0.45 ms on the Mac).
- After the sitting, with Thomas's OK: copy the headset's state cache (now recorded on fe2) to the M1 and run
  `tools/cache_overlap.py` against seed v2. Against the headset's older cache (recorded on fe1) the seed had 683
  of its 983 stereo entries exactly, with 224 near misses; a cache from the same build says whether those were
  the build or the scene.
