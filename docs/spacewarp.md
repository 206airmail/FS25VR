# App spacewarp (issue #17 phase 2)

## Status: works

The gather warp (section 2, "Built so far" below; src/warp.cpp, the spacewarp parts of src/xr.cpp,
the captures in src/mvec.cpp and src/depth.cpp) works in the user's tests: the world moves smoothly
between game frames in vehicles, the cab stays put, no smear, thin parts are not doubled and a reel's
cut-outs stay closed. The forward splat is not built.

Settings:
- `spacewarp`: a player setting, default 2 (on), on the VR settings screen as Spacewarp Off / On
  (restart: the OpenXR session sets up the depth copies and the warp passes). 0 = off. 1 = test, not offered on the
  screen: set it by hand in settings.xml (fs25vr.ini only seeds a new settings.xml; the screen then
  shows "1 (test)"): the motion vectors are copied and summarized in the log every 10 s, nothing
  changes on screen.
- `spacewarpDebug` (expert, fs25vr.ini only): with spacewarp=2, 1 shows the motion field as colour
  instead of the warped image (see "Second revision"); with spacewarp=1 or 2 it also samples the
  vectors every second for implausible ones (`mvec: GUARD implausible vectors` lines).
- `spacewarpIsolate` (expert test, fs25vr.ini only): 1 runs the field pass but shows the eyes
  unwarped; 2 runs no field pass (only the captures).

Known limits:
- Needs DLSS Super Resolution or DLAA with `displayPlanes=4` and `asyncSubmit=1` (the vectors and
  depth are the DLSS inputs). While it warps, turn SteamVR Motion Smoothing off (it would warp the
  warp); without DLSS / DLAA it is still useful.
- Fallback (so the default can be on): without those the eyes go to the headset plain, as with 0.
  The vector and depth copies and the warp shaders are set up only at an OpenXR session with
  `asyncSubmit=1`, `displayPlanes=4` and `dlssStereo` 1 or 2 (`mvec::SetWanted`, `warp::Init` in
  src/xr.cpp; the DLSS hook itself needs the last two, src/upscaler.cpp), so otherwise nothing is
  copied or compiled (with `asyncSubmit=0` the session logs "spacewarp: 2 needs asyncSubmit=1; not
  warping"), and the 10 s `spacewarp:` stats line is left out in such a session. With those set
  but TAA, FSR or XeSS chosen in the game, the copies and shaders are set up but nothing arrives:
  every pair without new vectors and depth for both planes or with unusable ones is not warped (`SpacewarpField`'s
  reason in the `spacewarp:` lines) and is submitted as without spacewarp (depth layer, turn
  correction), a lasting reason at once.
- A thin fast part (a reel's tines) may lag slightly behind its place: a hole is never filled from
  far behind the part, it keeps the part as rendered (see "White boxes" and "Thin parts" below).
  Where the motion within one surface parts strongly (a tine against the reel tube), the warp is
  reduced toward the plain image (see "Blocky edges on moving parts").
- The trailing edge of a part moving over a far background is stretched by its disocclusion width.
- The game's Volumetric Fog Quality 'High' corrupts the left eye with or without spacewarp (#57).

Logs: the 10 s stats block has a `spacewarp:` line (pairs and headset frames warped, GPU cost of
the field pass and the warp) and the search line; with `spacewarp=1` or `2` an `mvec:` summary per
plane about every 10 s.

## The problem

With `turnReprojection=2` every eye image is submitted with its render pose turned by the vehicle's
heading change since it was rendered (src/xr.cpp `TurnCorrectedPose`, `PredictYaw`). That is exact
for the world outside, but the runtime turns the whole image, so the cab interior, which moves with
the camera, is turned too: near cab parts (the railing outside the window) ghost ahead of and behind
their real place in hard turns, and SteamVR Motion Smoothing, which warps between our submissions,
makes it worse. A yaw per image cannot tell cab pixels from world pixels. Per-pixel motion can: the
game already computes it for DLSS.

## Phase 1: what is captured (src/mvec.cpp)

- The motion vectors the engine tags for DLSS (Streamline `slSetTagForFrame`, buffer type
  `kBufferTypeMotionVectors` = 1), per display plane (plane = eye with `displayPlanes=4`), read like
  the depth tag in src/depth.cpp (same Streamline type GUIDs, same lifecycle handling: copied at the
  tag when valid only then, else at the evaluate) and copied into our own texture in the engine's
  command list. Only with DLSS / DLAA through the two-plane DLSS hook.
- `slSetConstants` (`sl::Constants`): `mvecScale` (+360), `jitterOffset` (+352), `clipToPrevClip`
  (+224), `motionVectorsInvalidValue` (+440) and the Booleans `cameraMotionIncluded` (+445),
  `motionVectors3D` (+446), `reset` (+447), `orthographicProjection` (+448), `motionVectorsDilated`
  (+449), `motionVectorsJittered` (+450). The offsets come from the Streamline SDK header layout
  (`sl_consts.h`); the ones up to +444 are confirmed by the depth code's sane readings, the Booleans
  are checked to hold 0..2 ("layout suspect" in the log otherwise).
- Every 10 s per plane, 9 rows of the copy are read back (CopyTextureRegion into a readback buffer,
  read 1 s later) and summarized in one `mvec: plane N copy K:` log line: mean / max |mv| in pixels
  (raw value x mvecScale x extent), centre third vs outer border, the mean signed vector, the share
  under 0.5 px, and the motion `clipToPrevClip` alone predicts for the far centre of the image
  (computed in both matrix conventions; the one that matches the measured centre tells which is
  right).

What the user run must show (see the test in the hand-off):
1. Format and size: the `mvec: plane N: copying` line (expected R16G16_FLOAT = format 34, the
   engine's "Converted Motion Vector Target", sized to the max render size, tag extent = render size).
2. Units: `mvecScale` near 1/width, 1/height means the vectors are in pixels; near 1, 1 means they are
   already normalized.
3. Standing still, head still: mean |mv| well under 1 px on both planes. If instead the mean signed
   x of the two planes has opposite signs, largest where near geometry (the cab) is in view and ~0 on
   far world pixels, the engine's previous-frame camera is the OTHER eye's (one camera history for
   two planes): the vectors then carry stereo disparity and must be corrected with our two eye poses
   before use. This is the biggest unknown.
4. Turning in a vehicle with the head still: the edge / world mean grows with the turn rate, the
   share under 0.5 px stays roughly the share of cab in view, `cameraMotionIncluded` = 1, and the
   predicted far-centre motion matches the measured centre mean in sign (direction current ->
   previous: turning right moves the previous position of a far point to the right of the current
   one, i.e. a positive x).

## Phase 2 design

### Principle

Extrapolate each finished eye image, per pixel, from the time it was rendered for to the display time
of the headset frame being submitted, using the game's motion vectors with the head's own motion
taken out, and submit it with its plain render pose. The runtime then corrects only head motion
(which it measures better than we can), the cab stays put (its pixels have no motion relative to the
head), and the world moves with the vehicle. Spacewarp replaces `turnReprojection=2`: with it on,
`TurnCorrectedPose` returns the plain eye pose (no yaw faking), otherwise the turn is applied twice.

### 1. Removing the head motion

The engine's vectors (with `cameraMotionIncluded` = 1) hold everything that moved between the
plane's previous and current camera: vehicle motion, head motion, animated objects. The runtime
already reprojects head motion from the submitted pose, so the head part must come out:

    mv_rel(p) = mv(p) - mv_head(p)

`mv_head` is the flow a static scene (static relative to the tracking space, i.e. the cab) would
have from the head moving alone: reconstruct the pixel's view-space position from our depth copy and
the plane's projection (`cameraViewToClip`, already read by depth.cpp), move it by the relative eye
pose prev->cur in LOCAL space (both poses are known: `FrameRecord::eyePose[2]` of this and the
previous render of the same plane, src/xr.cpp ~78; with displayPlanes=4 that is the previous game
frame), project with the same projection, subtract. Cheap (one depth
fetch, a 4x4 and a divide per pixel) and exact for rotation and translation. What is left is motion
relative to the cab: ~0 on cab pixels, the vehicle's motion on world pixels, plus animated objects.
If the run shows the engine using the other eye's camera as the previous one (point 3 above), the
same formula with the OTHER eye's previous pose removes that too.

Velocity: `v = -mv_rel / dt_game` (pixels per second, current->previous inverted), `dt_game` = the
time between the two game frames' predicted display times (frame lock: `FrameRecord::target`
slots x the headset period; free-running: their own predicted times), not a constant.

### 2. The warp (forward extrapolation)

Displacement at the headset frame: `d(p) = v(p) * dt`, `dt = displayTime(headset frame) -
displayTime(the frame was rendered for)`, clamped to ~0..60 ms (beyond that a hitch is better shown
as a hitch). Forward extrapolation is a scatter problem (each source pixel goes somewhere);
a plain gather of `v` at the destination smears edges. Proposed, all at render resolution for the
field and display resolution only for the final fetch:

1. Splat (compute, render res, one thread per source pixel): target `q = p + d(p)`; write
   `InterlockedMax(packed(depth(p), p))` into a uint64 buffer at `q` (with depthInverted = 1, which
   the game uses, the larger depth is nearer, so the nearest source wins: depth orders occlusion;
   standard Z would use InterlockedMin). A uint32 cannot hold depth plus a 22-bit pixel index, so
   this needs 64-bit typed UAV atomics (SM 6.6, check device support) or two passes (depth max,
   then the index of the sample matching it). Optionally 2x2 splat to avoid cracks.
2. Fill (compute, render res): empty targets are disocclusions (the world revealed behind the
   railing on its trailing side). Fill from the neighbour (small search, e.g. 8 taps in a ring) with
   the FARTHEST depth (background), not the nearest, so the railing is not stretched into the hole.
   Result: a backward offset field `src(q) - q`.
3. Resolve (pixel shader, display res, one full-screen pass per eye): sample the eye image (the DLSS
   output in the staging texture) at `q + offset(q * renderScale) / renderScale`, bilinear. This pass
   replaces the plain staging -> swapchain `CopyResource` for the eye chains.

Cheaper fallback if the splat is too costly: gather with 2-3 fixed-point iterations
(`q0 = q - v(q) dt`, `q1 = q - v(q0) dt`, ...) plus a depth-nearest 3x3 dilation of `v`. Fewer passes,
no atomics, more edge artefacts. Start with the gather to prove the pipeline, then add the splat.

`dt == 0` (the headset frame the image was made for) skips the field passes and is the plain copy.

### 3. Where it runs

On the compositor thread, every headset frame, per eye, in `RecordStagingCopies` (src/xr.cpp ~3194)
on the compositor's own queue: the eye entries (chains 0, 1) record the warp instead of
`CopyResource(img, staging)`; the menu quad, HUD and depth chains stay copies. Today a held pair
(frame lock: one game frame every N headset frames) is copied once and its swapchain images are
reused; with spacewarp every headset frame needs a fresh warp of the same staging pair with a larger
`dt`, so the eye copies run every headset frame (the staging pair stays readable: sets are only
reused after `kSets` game frames). The motion vector and depth copies must therefore live per
staging set like the eye images (copied at Present next to `CopyDepth`, src/xr.cpp ~2966), so the
warp of a held pair reads the vectors of that pair, not of the frame the game is drawing.

Swapchain images are handed out as render targets, so the resolve is a full-screen draw into the
image's RTV (like src/blit.cpp), not a UAV write; the splat/fill buffers are our own UAV textures.
The pass needs the compositor thread to have a root signature / PSO / descriptor heap of its own
(today it only records copies).

### 4. Interactions

- turnReprojection: spacewarp=2 overrides turn=2 for the eye layer (plain pose). turn=1/2 stays the
  fallback whenever the warp has no vectors (non-DLSS upscaler, missing tag, `reset` set, scene cut).
- Frame lock and resubmits: as above; the warp makes resubmitted headset frames move instead of
  repeat, which is the point. SteamVR Motion Smoothing engages on frame timing (missed compositor
  deadlines, GPU time), not on image content, and the warp adds GPU work every headset frame, so it
  can engage more, not less; it must be off for spacewarp tests (it would warp our warp).
- DLSS jitter: if `motionVectorsJittered` = 1 the vectors contain the jitter delta (sub-pixel);
  subtract `jitter(cur) - jitter(prev)` (both from `slSetConstants`). Sub-pixel either way.
- Dilated vectors (`motionVectorsDilated` = 1): fine for extrapolation (edges take the nearer
  object's motion); the splat's depth must then be the dilated (nearest) depth too.
- HUD: separate quad / cylinder layers (hudLayer), untouched. A HUD composited into the eye images
  has no vectors (zero motion) and stays put: correct.
- Depth submission (`submitDepth=1`): the submitted depth must match the warped image, else the
  runtime's positional reprojection pulls the warped pixels back. Warp it with the same offset field
  (nearest fetch, render res, cheap); first version may simply not submit depth with spacewarp.
- Menu screen / cutscenes / camera switches: `reset` = 1 or a camera discontinuity (huge mean |mv|)
  disables the warp for that frame.

### 5. Cost estimate

Render res ~2032x1696 = 3.4 Mpx per eye; display (DLSS output) ~3048x2544 = 7.8 Mpx per eye; at
90 Hz, both eyes:
- head-motion removal + velocity: folded into the splat, ~3 fetches per render pixel;
- splat + fill: ~2 x 3.4 Mpx per eye, atomics: ~0.3-0.5 ms per eye on an RTX 4080-class GPU;
- resolve: 7.8 Mpx per eye, one bilinear fetch + one field fetch: ~0.15 ms per eye (it replaces a
  copy of the same size, ~0.05 ms).
Total ~1-1.5 ms of GPU per headset frame (~10-15% of an 11.1 ms frame), on the compositor's queue,
competing with the game. The gather fallback is about half. Memory: per staging set and eye one
R16G16F vector copy (14 MB) and one depth copy (already there), plus two render-res field buffers.

### 6. Open risks

1. Previous-camera semantics per plane (point 3 of the run): if the engine keeps one camera history
   for two planes, every vector carries the eye separation; fixable with our poses, but it must be
   known first.
2. Sky / far pixels and transparent geometry (glass, foliage alpha, particles, wipers, the dashboard
   screens): no or wrong vectors; the cab glass in particular may carry the world's motion while the
   cab frame does not.
3. Disocclusion at the cab window edges is exactly where the user looks; fill quality decides
   whether the railing looks better than with turn=2.
4. Non-linear motion (turn rate changing) over dt up to ~30 ms at frame lock 3: small; acceleration
   could be added from two vector sets.
5. GPU time on every headset frame; when the game is GPU-bound the warp competes with it. Needs the
   compositor queue's priority and a measured cost (profile=1).
6. Only the DLSS / DLAA path has vectors; TAA, FSR, XeSS keep turn=2.
7. Streamline Constants Booleans after +444 are from the SDK header layout, verified only by
   plausibility in the log.
8. Phase 1 reads its diagnostic readback 1 s after recording it, without a fence (torn stats at
   worst). Phase 2's per-staging-set copies must be ordered by fences (the game fence the eye
   staging already uses), never by time.

## Built so far (phase 2, first version: gather)

Run-1 findings it relies on (spacewarp=1 log, 2026-11-30): R16G16_FLOAT vectors at render size,
mvecScale = 1/size (pixels), cameraMotionIncluded 1, not jittered or dilated, depthInverted 1, the
measured centre motion matches clipToPrevClip in the row-vector form, direction current -> previous
(`uv_prev = uv + mv * mvecScale`), and no sign of the other eye's camera being used as "previous".

- Field pass (game queue, at Present, per pair and eye, render resolution; `warp::RecordField`):
  in a 3x3 neighbourhood the nearest texel by depth (1/distance, so either depth direction works),
  then `field = headFlow - mv * mvecScale` (uv per game frame, previous -> current, relative to the
  head), clamped to 0.08 uv; non-finite, invalid-value or absurd (> 0.5 uv) vectors give 0.
  `headFlow` reprojects the texel's view position (depth + the plane's tangents) with the relative
  eye pose current -> previous (the previous two-plane frame's `eyePose`, translation x worldScale)
  and the previous frame's tangents. Written into a per-staging-set, per-eye R16G16_FLOAT texture,
  ordered by the game fence (`Published::warpWritten`, also in `PairDone`).
- Warp (compositor queue, every headset frame, per eye; `warp::RecordWarp`): a full-screen draw into
  the swapchain image instead of the copy, `f = clamp(displayTime(headset frame) - displayTime(pair),
  0, 60 ms) / dtGame` (at most 3), three fixed-point steps `d = f * field(uv - d)` (|d| at most
  0.06 uv), then the image at `uv - d` (bilinear, clamped to the image). f < 0.01 is the plain copy. When no new pair is due the shown pair is warped again
  into a fresh swapchain image (`SwRewarpSet`), so held / resubmitted frames move.
- Warped pairs are submitted with the plain eye pose (no turnReprojection yaw) and without depth
  (the submitted depth would be the unwarped image's). The HUD / menu layers are untouched.
- Not warped (shown exactly as without spacewarp, reason logged on change as `spacewarp: not
  warping: ...`): no new vectors or depth for both planes, constants unreadable, `reset`, no camera
  motion in the vectors, 3D / orthographic vectors, no mvecScale, no previous two-plane frame (the
  frame before must be the previous one), recentred, game frame interval outside 4..100 ms, head
  pose jump (> 20 deg or 25 cm between frames), field pass not recordable.
- 10 s line `  spacewarp: N pairs warped, M not (last reason), headset frames warped (re-warps of a
  held pair), GPU field pass / warp ms` (timestamp queries on both queues).

Known limits of this version: gather artefacts at depth edges (the railing's trailing edge smears
a little instead of revealing the world behind it; the splat + fill of section 2 is the fix); a HUD
drawn into the eye images (hudLayer off) is warped with the scene behind it; no acceleration term.

### Second revision (after the first user test, 2026-11-30)

The test of the first version showed black and white flashes (also looking straight ahead) and thin
cab structures still smearing on turns. Changes:

- Game frame interval: measured with QPC between the two frames' camera placements (`GetHeadView`),
  lightly smoothed (0.75 x this interval + 0.25 x a running average), instead of the difference of
  their predicted display times. The display times step in whole headset frames (frame lock: the
  slot difference), so after an overrun or a hitch they were 4-7 headset frames apart; the logged
  "game frame 44-78 ms" values were all taken right after such a disruption (the state line is
  logged only when warping resumes). The 10 s line now reports both (measured / display-time
  spacing). Range 4..150 ms (measured).
- Sky / cleared depth (raw depth == the far plane value): its motion is taken from `clipToPrevClip`
  (row-vector form, the camera's motion alone) instead of the vector texture. The run-1 summaries
  show no zero vectors while the camera moved, so the engine probably writes camera motion there
  already; this only removes the dependence on it.
- Bounds: field per game frame 0.08 uv, total displacement 0.06 uv, extrapolation at most 3 game
  frames; the final fetch is clamped to the image.
- No switching of pose / depth for single unwarped pairs: after a warped pair, the next 90 pairs
  that are not warped for a passing reason (head jump, camera cut, odd interval, recentre) are
  still submitted plain (plain render pose, no depth), just not extrapolated (`Published::plain`); a
  lasting reason (no vectors, no depth, ...) ends that at once.
- Both eyes or neither: the warp is recorded only when it can be for both eyes (`warp::CanWarp`); a
  held pair that cannot be warped is not copied again (its images stay up).
- Expert `spacewarpDebug=1` (fs25vr.ini only): the eyes show the field instead of the warped image:
  red = sideways, green = up/down motion per game frame relative to the head (full at 1/50 of the
  view), over a dim grey copy of the image; black = no motion. The cab should be black, the world
  coloured while driving or turning, the sky coloured only while the vehicle turns.

The acquire -> release paths were audited for black flashes: every released eye image is written in
that headset frame (a warp, or the copy it falls back to); an image that nothing is recorded into is
held, never released, so the runtime keeps showing the previous one.

### Left-eye corruption (user test of a7ca293, 2026-11-30): the game's fog, not spacewarp

Resolved: the cause was the game's Volumetric Fog Quality 'High' (#57), which shows the same
garbage without spacewarp. The audit and isolation steps below are kept for reference.

Symptom: with spacewarp=2, intermittent blocky tiled garbage over most of plane 0 (left eye) in the
game's own back buffer (the desktop window too), a strip at the bottom intact, plane 1 clean.

Audit (no root cause found in the code): every GPU write of the spacewarp code goes to our own
resources. Inside the engine's lists only the two copies at the DLSS evaluate (vectors 0xc0, depth
0xe0 -> COPY_SOURCE -> back, the tag's state) touch engine resources, and both also ran in the
phase-1 test (spacewarp=1 with submitDepth=1, which the player settings have on), where nothing was
seen. The DLSS evaluate never failed (`dlss: last 5 s` lines: no errors on either viewport). What
phase 2 adds: the field pass on the game queue at Present (our copies COPY_SOURCE -> PIXEL_SHADER_RESOURCE
-> back, our field textures, a wait for the compositor fence) and the warp draws on the compositor
queue (staging and field read, swapchain images written). Neither names an engine resource, so the
fault is either timing that exposes an engine-side hazard, or an engine fault that also exists
without spacewarp. The tiled look (scene colours in 64 KB-tile-sized blocks, a straight lower edge)
fits DLSS history reprojected with garbage vectors, or the memory of another resource.

Isolation (expert, fs25vr.ini only), each a separate run, same drive:
- `spacewarp=1`: captures only; at Present only the depth copy of submitDepth=1 (the phase-1 state).
- `spacewarp=2` + `spacewarpIsolate=2`: captures taken, no field pass, nothing warped.
- `spacewarp=2` + `spacewarpIsolate=1`: field pass at Present, the headset gets plain copies.
- `spacewarp=2` (normal).
isolate=1 pairs go to the headset plain (no depth layer, no turn correction), isolate=2 pairs as
without spacewarp (depth, turn correction); neither touches the game's back buffer. Leave
spacewarpDebug=0 for these runs (with isolate=1 its log lines still say the field is shown).
Garbage only in the last one: the compositor's warp draws; from isolate=1 on: the game-queue field
pass; from isolate=2 or spacewarp=1 on: the captures (or not spacewarp at all: then test spacewarp=0).

Guards and logs: `mvec: plane N: engine motion vector resource` (the engine's resource per plane and
our copies, logged on change, 8 at most), `mvec: GUARD` (a tag naming one of our copies, a changed
tagged state), `spacewarp: field pass (game queue ...)` once (the four inputs and the fence it
waits for), `spacewarp: GUARD` (the inputs not four distinct textures); these cost nothing per
frame. With spacewarp=1 or 2 the vectors are read back (9 rows) for the summary line about every
10 s; with spacewarpDebug=1 also every second, and a sample with non-finite vectors or one over a
quarter of the extent is logged about a second later as `mvec: GUARD implausible vectors: plane N ...`
(60 at most): garbage vectors fed to DLSS at the time of a flash show up there.

### Thin parts doubled on turns (user test, 2026-11-30): depth-ordered backward search

Symptom: in turns, thin vehicle parts (railings, the tines of a combine header) showed twice, side
by side; thick cab parts were fine. Cause: not a missing dilation (the field pass already takes the
nearest texel's vector in 3x3), but the warp's plain fixed point `d = f * field(uv - d)`. Beside a
thin part that does not move (field ~0) in front of a world that does (D = f x its motion), the
output pixels from D to D + width past the part are a disocclusion: the world they should show was
behind the part. There the iteration flips between the background (d = D) and the part (d = 0), and
after an odd number of steps it fetched the part: a second copy of it D away. A bilinear fetch of
the field also blended the part's motion with the background's at its edges.

Fix (warp pass only; the gather was kept rather than the splat of section 2 because it needs no
atomics, no compute pass and no extra buffers per eye, and the failure is in the search, not in
the gather as such):
- The field texture is R16G16B16A16_FLOAT: xy the motion as before, z = 1/distance of the (dilated)
  nearest texel. The warp reads it at the nearest texel (no blending across depth edges).
- Backward search: candidates p_0 = uv, p_k+1 = uv - f * field(p_k), five of them. A candidate is a
  solution when p + f * field(p) lands within 0.75 field texel + 15% of its displacement of uv.
  Depth decides only between layers more than 5% apart in z: a nearer layer's solution wins (a part
  in front keeps its place); within a layer the later (better converged) solution wins, so smooth
  surfaces warp as with the plain fixed point.
- No solution and the candidates span two layers: a disocclusion. It is filled with the source pixel
  of the farthest candidate (the background side), i.e. the background next to the part; unless
  that lies far behind uv's own surface (see "White boxes at a fast reel's tines": uv keeps its own
  pixel). No solution on one surface: the last candidate (the plain fixed point).
- The field is read at the nearest texel, so the displacement steps at field texel edges (sub-pixel
  at the usual turn rates; bilinear within a layer would be the next refinement: done, see "Blocky
  edges on moving parts" below).
- spacewarpDebug=1 adds blue where a hole was filled (magenta: a hole that kept its own pixel).
- 10 s line `  spacewarp search (every 256th display pixel, N sampled): moved X%, holes filled from the
  background Y%, nearest-depth pick differs from the plain fixed point Z%` (since the "Blocky edges"
  revision also `, warp reduced (motion spread within a surface) R%`) (counters in the warp
  pass, read back with the compositor's GPU timer). Z > 0 while turning is the new path changing
  pixels the old one got wrong; holes should be a small share, near thin parts only.
- The turn line reads `turn correction: off for warped frames (N headset frames)` when pairs were
  warped (they are submitted with the plain pose and bypass TurnCorrectedPose).

Memory: the field textures double (8 bytes per render-res texel, 6 textures).

### White boxes at a fast reel's tines (user test of 0011290, 2026-11-30): holes held at their own source

Symptom: where a combine reel's tines (rotating fast, close to the user) cross, a small bright box
flashed near the tine tips. Log: holes 3.4-5.5% of the sampled pixels (1-2.5% before), so the hole
fill was busy there. (The "N sampled" count is right: 3048x2544 per eye / 256 x 2 eyes x 615 warped
headset frames per 10 s = 37 M.)

Cause (likely, from the shader; not seen in a capture): in the trailing disocclusion of a moving thin
part (where the tine was in the source and no longer is) the candidates are p_0 = uv (the tine), p_1 =
uv - f x the tine's motion (the background past it), p_2 = uv again. The farthest candidate is p_1, a
whole tine displacement away (tens of pixels at the tips), and the fill fetched its pixel: whatever
lies there, often the bright sky past the reel, as a box the size of the hole. The static-railing
case of the previous fix does not do this: there the farthest candidate is uv itself.

A first fix (1728e7c) walked from uv toward the farthest candidate and filled from the first point
under 95% of the front's 1/distance: no help. A frozen frame (SteamVR overlay, photographed) showed
it: where the tines rise in front of the reel's centre tube, small rectangles showed the grass far
behind, through both the tine and the tube (gone with spacewarp=1). The tube is within 5% of the
tines' 1/distance, so both counted as the front layer and any fill from "behind the front" reached
the ground: a thin part that should stay visible became a see-through hole.

Fix (1728e7c's walk removed): a hole never fills from a surface far behind uv's own (the farthest
candidate's 1/distance under 70% of uv's, i.e. at least ~43% farther; a tighter ratio would catch a
single receding surface such as grazing ground, where a held patch tears against its warped
neighbours): such a pixel keeps its own source, the part as rendered. A thin part lags a little
behind its extrapolated place instead of turning into a hole; the price is that the trailing edge of
any part moving over a far background (another vehicle, a tree trunk against far terrain on a turn)
is stretched by its disocclusion width instead of filled with the background. Holes whose
farthest candidate is on uv's own surface fill from it as before; beside a static railing that is uv
itself, so the thin-static fix is unchanged. Chosen over "the nearest surface behind, by an absolute
depth step": the field carries one depth per texel (the 3x3 nearest), so the tube under a tine is
not reliably visible to the search, and a wrong guess is a hole; holding never shows what is not
there. spacewarpDebug=1 shows these pixels in magenta; the search line reports them as "(of them X% not
filled: a moving part kept its own pixel)"; near 100% of the holes while driving past things would
mean the rule is too general. The counter buffer is now 8 uints (5 in use).

### Blocky edges on moving parts (user VR View shot of 3d083ab, 2026-11-30): depth-aware field reads, reduced warp where the motion parts

Symptom: on warped frames the edges of moving parts (a combine reel's spider arms, the tines near the
hub, the header frame) were stair-stepped and blocky, some tines broken into fragments; plain frames
were clean. Causes: (1) the warp read the field at the nearest texel, and the field is at render
resolution (2032x1696) while the eyes are 3048x2544, so the displacement stepped in blocks of ~1.5
display pixels per field texel times f; (2) the vectors are linear, and where neighbouring texels of
one surface move differently (a tine and the tube behind it within 3% depth, the 3x3 dilation
mixing them; the reel's motion is also a rotation the vectors only approximate) the warp folds or tears the image at texel scale.

Fix (`field`, `FieldAt` and `warp` in src/warp.cpp):
- Depth-aware bilinear field read: of the four field texels around uv, those within 3% of the nearest
  texel's 1/distance (its layer) are blended with bilinear weights; the others are left out. Within a
  surface the displacement is smooth; across a depth edge the nearest texel's layer keeps its own
  motion as before (thin parts are not blended with the background, so the doubled-thin-part fix
  holds). z stays the nearest texel's 1/distance, so the search's layer test, the hole test and the
  70% "kept" rule for reel cut-outs are the same rules (the candidates move a little, since xy is now
  blended, so the hole and kept shares can shift slightly). Four loads per candidate instead of one.
- Motion spread (field pass, the field's w, unused before): the largest difference, in field texels
  per game frame and per texel of distance (a gradient), between the chosen (3x3-nearest) texel's raw
  vector and those of the 3x3 texels within 3% of its 1/distance (sky, invalid and absurd vectors left
  out; at most 64). The warp blends it like xy, so it is
  continuous within a surface. `g = f x max(spread at uv, spread at the chosen source)` is how far
  neighbouring texels' displacements part at this extrapolation, per texel. From g = 0.75 the
  displacement is scaled down toward the plain image (`src = uv + (src - uv) x keep`, `keep = 1 -
  smoothstep(0.75, 2, g)`); from 2 on (neighbours cross over: a fold) uv shows its own pixel: a slightly lagging part instead
  of fragments. In a filled hole with a high spread the part may smear a little into its own
  disocclusion instead of showing the background.
- What raises the spread (expected, not yet measured): motion discontinuities within one 3% layer,
  such as a tine against the reel tube behind it or the reel's arms against the static header frame.
  A rigid rotation alone has a gradient of omega per game frame (~0.14 at 1 rev/s and 45 fps), a
  turn or a plain translation far less. The ground's flow gradient looking sideways is about
  (metres moved per game frame) / (camera height) per row: ~0.1 for a tractor at 30 km/h (cab ~3 m up) and
  30 fps, ~0.5 for a fast car at 30 fps, which would be reduced at f > 1.5 (held pairs, low fps):
  the case to watch.
- spacewarpDebug=1 shows the reduced pixels in cyan (brighter: closer to the plain image), over the
  field colours; magenta (kept) and blue (hole) as before.
- The 10 s search line ends with `warp reduced (motion spread within a surface) X%` (sampled pixels
  with keep < 0.99; counter 6 of the 8). The "nearest-depth pick differs" share compares the search's
  choice before the reduction. Expected: ~0 while driving or turning with nothing animated in view,
  a small share with a running reel in view, cyan only on the reel and header in the debug view. A
  large share, or cyan on the ground or the world in a turn, would mean the 0.75 threshold is too low.

Cost: the warp's field fetches go from 5 to 20 loads per display pixel (cache-local; the debug view
adds 4), the field pass from 9 to 18 loads per render pixel once per pair. The previous warp
measured ~0.23 ms per headset frame for both eyes; check the `warp ... ms` figure in the
`spacewarp:` line.

Issue #62 (g_retired pushed without g_mtx in mvec.cpp `Record`): not a race; the `lock_guard` taken
before the guards in `Record` is held to the end of the function and covers those pushes. A comment
there now says so.
