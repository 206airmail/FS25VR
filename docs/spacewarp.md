# App spacewarp (issue #17 phase 2)

## Status: works

The warp is a forward splat (section 2, "How it is built" below; src/warp.cpp, the spacewarp parts of
src/xr.cpp, the captures in src/mvec.cpp and src/depth.cpp). Before it a backward search (gather) was
in use; in the user's tests it moved the world smoothly between game frames, kept the cab put and thin
railings single, but lost, doubled and tore the parts of a turning reel. The splat is checked offline
(tests/warptest.cpp, "Offline test"); not yet in the game.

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
- A disocclusion wider than a few pixels is a stretched copy of the background beside it.
- A part that rotates fast is moved along its linear vectors (it grows by the second-order term); the
  image's antialiased edge pixels go with the part, so a one-pixel fringe of the old background can
  show around it. The depth and vectors are jittered by up to half a texel against the DLSS image, not
  corrected for.
- The game's Volumetric Fog Quality 'High' corrupts the left eye with or without spacewarp (#57).

Logs: the 10 s stats block has a `spacewarp:` line (pairs and headset frames warped, GPU cost of
the field pass and the warp) and the splat line; with `spacewarp=1` or `2` an `mvec:` summary per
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
displayTime(the frame was rendered for)`, clamped to 0..60 ms (beyond that a hitch is better shown as a
hitch). Forward extrapolation is a scatter: each source pixel goes somewhere. A backward search (p with
p + d(p) = uv, from p0 = uv) cannot replace it: on a static pixel p0 is a solution, so a part that
arrives there is never tried (its leading half, or a whole bar thinner than its displacement, is
lost), and behind it the old part is kept (doubled). So the field is splatted, at render resolution,
and the image is fetched at display resolution from what the splat has around each pixel:

1. Splat (compute): each field texel goes to the (up to four) target texels around its landing point,
   `InterlockedMax(nearness 14 bits | source offset 18 bits)` into an R32_UINT texture, nearest wins.
2. Rims and fill (compute): target texels nothing (clean) landed on get a source texel to fill from.
3. Resolve (pixel shader, one full-screen draw per eye; replaces the plain staging -> swapchain copy).

`dt == 0` (the headset frame the image was made for) is the plain copy.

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
The passes need the compositor thread to have a root signature / PSO / descriptor heap of its own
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
competing with the game. (Measured: "Offline test" below.) Memory: per staging set and eye one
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

## How it is built

Run-1 findings it relies on (spacewarp=1 log, 2026-11-30): R16G16_FLOAT vectors at render size,
mvecScale = 1/size (pixels), cameraMotionIncluded 1, not jittered or dilated, depthInverted 1, the
measured centre motion matches clipToPrevClip in the row-vector form, direction current -> previous
(`uv_prev = uv + mv * mvecScale`), and no sign of the other eye's camera being used as "previous".

- Field pass (game queue, at Present, per pair and eye, render resolution; `warp::RecordField`): per
  texel `field = headFlow - mv * mvecScale` (uv per game frame, previous -> current, relative to the
  head), clamped to 0.08 uv; non-finite, invalid-value or absurd (> 0.5 uv) vectors give 0. `headFlow`
  reprojects the texel's view position (depth + the plane's tangents) with the relative eye pose current
  -> previous (the previous two-plane frame's `eyePose`, translation x worldScale) and the previous
  frame's tangents. Not dilated: a splat must move exactly the texels of a part. Written into a
  per-staging-set, per-eye R16G16B16A16_FLOAT texture (motion, 1/distance, flag), ordered by the game
  fence (`Published::warpWritten`, also in `PairDone`). The flag: rim = beside (3x3) a nearer texel
  that moves differently relative to the head (as the warp moves both; over 0.75 texel per game
  frame; when under 2 texels, only if 3% nearer: a rotating part's own rows are a little nearer each
  and move a little differently, and taking them for
  rims cut serrations into the reel's tines' leading edges, 191800), stored as that speed (texels per game frame,
  the largest of them; so >= 0.75); 0.5 = edge, beside one far behind it (1/distance under 90%); 0 =
  clean. The warp counts a rim as one only once f x its speed passes half a texel (the part has moved
  off it); before, it is a mixed texel (0.5) that shows what is there, so f = 0 is the image exactly.
  The image's antialiased edge reaches into both, so their colour
  is mixed with another surface's.
- Warp (compositor queue, every headset frame, per eye; `warp::RecordWarp`): `f = clamp(displayTime(headset
  frame) - displayTime(pair), 0, 60 ms) / dtGame` (at most 3); f < 0.01 is the plain copy. When no new
  pair is due the shown pair is warped again into a fresh swapchain image (`SwRewarpSet`), so held /
  resubmitted frames move. Total displacement at most 0.06 uv. The lists are direct ones, so the compute
  passes sit in the same list before the draw; the splat texture (one per eye, R32_UINT, the vector
  texture's size) is cleared, written and read within it.
  - `splat`: see section 2. A moving surface that goes on behind something nearer and narrow (a bar behind
    a tine: seen again within 14 texels on its other side) is also splatted where its hidden part comes out, as a rim
    texel with the colour of its edge: else the static ground lands there and cuts the bar (191721). A rim texel keeps its place in depth (it hides what is behind it) but is
    marked (bit 18 clear) and not shown as it is: a clean texel of the same surface close by replaces it
    (`rims`), else it stays. Without this the outline of every part stays behind when it moves away
    (measured offline: g 2.5 -> 6% bad pixels).
  - Edges (`warp`, per surface): where the coverage is partial, the share of the image's pixel that is the
    surface is taken from its colour between the surface's (one texel in, across the coverage's
    gradient) and what was behind it in the source (1.5 texels out); the pixel minus that background
    share goes with the surface and the rest is the new background. So the antialiased edge moves with
    the part at display resolution instead of a texel-sized staircase of the coverage; with too little
    contrast (squared colour difference under 0.01) the coverage fade below is kept. The share is at
    least smoothstep(0.7, 1, coverage); a bound from above by the coverage (within 0.35, or 4 x
    coverage, or smoothstep(0, 0.5, coverage)) measured worse on the dumps.
  - A surface that lands around the pixel but does not cover it is not taken as its background (the
    stretched edge of a moving tine left dark specks behind it; also one the edge share drops when it is the nearest, with nothing drawn yet), unless
    nothing else is around (no surface covers the pixel in part either); a stretched hole fill is sampled only
    where its bilinear footprint is that surface and no rim texel, else at the fill texel itself.
  - `fill`: for a hole, in eight directions (up to 50 texels) the first texel something landed on. A
    candidate whose surface, followed back to the source, is hidden by something nearer is the
    background uncovered; one that just ends there is the part itself and only the last resort. The
    closest wins, with a surface far behind what hid it (under 70% of its 1/distance) at 1.5 times its
    distance, so a tine or bar leaving the reel's tube does not uncover the ground. A candidate whose
    source point is its own mixed edge texel (flag 0.5; not a rim, which says the surface goes on behind
    something nearer) ends there too (a hole ahead of a tine's leading
    edge, where the next tine was, took the tine's edge). A mixed texel
    decides the surface but not the colour (the closest clean one of that surface).
  - `warp`: the solid splat texels of the 2x2 around the pixel, nearest first: source point `p = x -
    d`, d refined by a bilinear read of the field texels that move with that surface (`Cover`, twice:
    the second read from the first's point); the
    share of them is the coverage, and 0.02..0.3 of it is faded, so an edge is at display resolution
    and takes the image's antialiased pixels with it (wider or narrower fades, and sampling drawn into
    the part, were worse offline on thin tines). What is left uncovered is the fill of a hole or rim
    texel beside the pixel, or another surface in the 4x4 around it: the source point where the surface
    is seen there, else its boundary stretched (`FillColour`; mirroring was worse).
  - "moves alike" (`Same`): displacement within 0.75 texel, or within 2 texels at 1/distance within 3%
    (strong gradients: ground close by, a rotation).
- Warped pairs are submitted with the plain eye pose (no turnReprojection yaw) and without depth
  (the submitted depth would be the unwarped image's). The HUD / menu layers are untouched.
- Not warped (shown exactly as without spacewarp, reason logged on change as `spacewarp: not
  warping: ...`): no new vectors or depth for both planes, constants unreadable, `reset`, no camera
  motion in the vectors, 3D / orthographic vectors, no mvecScale, no previous two-plane frame (the
  frame before must be the previous one), recentred, game frame interval outside 4..150 ms, head
  pose jump (> 20 deg or 25 cm between frames), field pass not recordable.
- 10 s line `  spacewarp: N pairs warped, M not (last reason), headset frames warped (re-warps of a
  held pair), GPU field pass / warp ms` (timestamp queries on both queues).

A HUD drawn into the eye images (hudLayer off) is warped with the scene behind it; there is no
acceleration term.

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
  coloured while driving or turning, the sky coloured only while the vehicle turns. Blue = a hole filled
  from the background, magenta = nothing found (the pixel's own source).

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

### What the warp must keep (user tests)

- Thin static parts (railings) in front of a moving world are shown once (0011290's case: offline d).
- No see-through box in a thin part or the tube behind it (3d083ab's case: offline e).
- A reel's bars, clamps and tines whole and single over the tube and over far ground, in both
  directions, and no slits at the rims of its end cap (offline a, b, c, g).

10 s line: `spacewarp splat (every 256th display pixel, N sampled): moved X%, a surface blended at
its edge Y%, holes filled from the background Z%, nothing found (the pixel's own source) W%` (counters in
the warp pass, read back with the compositor's GPU timer). W should be ~0.

The limits (0.08 uv per game frame, 0.06 uv in all: 183 x 153 pixels of a 3048 x 2544 eye) do not
explain the lost bars: offline, displacements of 24 pixels at a limit of 72 x 54 lose them with the
search and keep them with the splat.

### Offline test

tests/warptest.cpp runs the field and warp passes of src/warp.cpp (compiled in as it is) on analytic
scenes a..g (bars over a tube, both ways, end cap, railing, cut-out, plate, thin bars over far ground) at
f = 1 and 1.7 with jittered depth and vectors, writes source / truth / result PNGs and error numbers, and
times both eyes at 2032x1696 -> 3048x2544 (`-time`). Not built by default and not shipped:
`cmake --build build --target warptest`, then `build\warptest.exe <out dir>`. Another warp.cpp can be
put under the same test with `-DWARPTEST_SRC=<file>`.

### Replay of in-game captures

With spacewarp running, the screenshot key (Left Alt + P) also dumps what the warp read (src/shot.cpp,
src/warpdump.cpp), next to the PNG burst in the same folder:
- `warp.txt`: the header (below).
- `pair<p>_<left/right>_src.png`: the source (staging) image of game pair p, 24 bit, the stored 8-bit values
  (not converted; the shaders do not read alpha).
- `pair<p>_<left/right>_field.f16`: its motion field, the only other thing the warp reads: useW x useH texels,
  rows from the top, tightly packed, 4 little-endian halves each: forward motion per game frame with the
  head's own taken out (image uv, x right, y down), 1 / distance (game units), rim flag (rim speed,
  0.5 edge, 0; dumps made before the speed have 1 for a rim: the replay puts in the speed from the
  field's own (head-relative) motion around it, `RimSpeeds`, as the field pass does (up to the
  clamp to the largest shift); a rim that the field pass's present gate (a surface's own gradient)
  would not make gets its edge flag back; dumps that hold speeds from before that gate, or from the
  engine's vectors (before the field pass took them relative to the head: they differ by the head's
  parallax), are not corrected).
The first 3 game pairs the burst shows, each copied with the first headset frame that comes from it (plain
or warped); pairs still missing after the burst's last frame come from the next headset frames (at most
16). Where three fields would pass 200 MB (above about 2400x1700 texels: DLAA), 2 pairs. A burst frame
from a pair beyond these is listed with pair -1; a pair of larger fields than at the key press (a DLSS mode
or dynamic resolution change during the burst) is left out and logged. About 115 MB of readback memory and GPU copy per pair at
3048x2544 with 2032x1696 fields, once per pair, on the compositor's queue; nothing is made or copied
without the key. On disk about 28 MB per field, 10 to 15 MB per image: some 300 to 350 MB a burst.

`warp.txt`, text, one record per line, in this order:
```
fs25vr-warpdump 1
format <DXGI_FORMAT of the source and the warp target>
maxWarp <largest displacement, uv (warp.cpp kMaxWarp)>
worldScale <game units per metre> (newer dumps)
pair <p> frame <game frame number> seq <n> displayTime <XrTime ns> dtGame <s> dtRaw <s>
eye <p> <0 left, 1 right> use <useW useH> tex <field texture w h> image <w h> pose <orientation xyzw, position xyz (m)> tan <left right bottom top>
frame <k> pair <p> displayTime <XrTime ns> debug <0/1> warped <left right> f <left right> method <name> prev <p>
```
displayTime of a pair: what it was rendered for; of a frame: the headset frame's predicted one. f =
(frame's - pair's) / dtGame, limited as in xr.cpp; the other constants of the warp are the image size,
use and maxWarp. dtGame is the game frame interval before the pair (camera placement to camera placement,
QPC), smoothed; dtRaw the same as measured. pose: the raw LOCAL-space eye pose the pair was rendered from.

What f = 1 means against the next pair (frame number + 1): the field is the motion of the interval
before its pair, so f = 1 is that motion once more. The next pair is the true image at f = its dtRaw / this
pair's dtRaw (the replay prints it): exactly 1 only with even frame times and steady motion (the
simulation's own step is not measured). And the field has no head motion: the warped image is seen from
pair N's eye pose, pair N+1's from its own. The replay turns the truth into N's orientation and
frustum (bilinear; the part outside is black and not counted); the head's translation is only
printed: far surfaces are right, the cab is off by translation / distance. A still head needs neither.

`build\warptest.exe -replay <dir> [-out <dir>] [-crop x y w h] [-f x] [-debug]` runs the real passes on it
and writes side by side, per pair and eye, source | warped to f = 1 (or x) | truth, and, per burst frame
and eye, source | in game | replay | truth (default out: `<dir>\replay`). It prints per image the mean
difference, the share of pixels more than 30 off and the largest difference, within the crop: the
pair at f = 0 against its own image, at f = 1 against the truth (and the unwarped image against it),
each burst frame against the captured PNG (at its own f: 0 on the same GPU and driver when the dump is
complete; the last line
sums it up and says how many images were compared) and against the truth (meaningful at f near 1). `-f` replaces the
captured f, `-debug` draws the field as colour. A test of a changed warp.cpp: -DWARPTEST_SRC (it needs
`warp::GetField`).

`build\warptest.exe <dir> -dumptest` writes dumps of synthetic frames through the same code (shot.cpp, with lists
that were not submitted between) in three swapchain formats and replays them: bit-equal. Only in the game: the
xr.cpp side (the copies on the real queues, the real field and image formats, consecutive pairs under
the frame lock, the poses and times in the header, how late the burst makes headset frames).

Cost (RTX 5080, offline, both eyes, f = 1.7): warp 0.60 ms (end cap), 0.65 ms (railing), 0.82 ms (bars over
the tube), 0.90 ms (thin bars), each scene tiled over the whole eye, a worst case; the search took 0.55
ms. Field pass 0.08 ms per pair (before: 0.17 ms).

Issue #62 (g_retired pushed without g_mtx in mvec.cpp `Record`): not a race; the `lock_guard` taken
before the guards in `Record` is held to the end of the function and covers those pushes. A comment
there now says so.

### Interpolation between two game frames (`spacewarpInterp`, 2026-12-15)

`warp::RecordInterp` (src/warp.cpp, `kInterpShader`) makes the image between game frames n-1 and n instead of
pushing one on. With `spacewarpInterp=1` (expert, fs25vr.ini only, default, restart) the bridge shows it; its passes
and textures are made only then (`warp::WantInterp(true)`). 0: the extrapolation above, nothing else made.

- View: n's eye pose for 0 < f <= 1 (f = 0 returns n-1's image, which needs n-1's pose). The field is relative to the head, so in n's view a point of n at `p` is
  at `p - (1 - f) v`: the cab (v = 0) stays put, the world moves by its own motion, and the image would be
  submitted with n's render pose (the runtime corrects the head from there). In n-1's image the point is at
  `p + HeadFlow(p) - v`, which is the engine's own vector (the head terms cancel).
- `isplat`: n's texels go back along their motion, and mark which texel of n-1 they are. `iflow`: the
  motion n-1 -> n of n-1's texels, its own of the frame before corrected by the marks around it. `isplatp`:
  n-1's texels go on with it: what n hides, or shows smaller. `ifill`: what neither shows.
- `iplan`: for every texel of the view, where its surface is in the two images and which of them shows it there: not the
  one where something nearer covers it or is mixed into it. `iwarp`, the only pass at display resolution, reads no
  field: if the four texels around a pixel move alike (within a texel) and both images show them, it samples each image
  once, else it blends the four texels' own colours by their closeness. All decisions are at render resolution.
- `icurve`: the way between the two ends. The change of n's motion over the surface around a texel says how it turns
  in the image from n-1 to n; the texel then goes along that arc (`Back`), both ends exact, instead of the chord, on
  which the rim of a steering wheel shrinks (25 to 30 degrees a game frame in 20261215-202709). 0 (straight) where the
  change does not fit a turn or the arc would be under half a texel off.
- A texel of n-1 goes on only if n shows it or something nearer at the end of its way. Else its motion was not found (n
  placed the surface elsewhere) and it would be drawn twice: the broken second rim outside the wheel.
- With the interpolation the field's limit is 0.25 uv per game frame instead of 0.08 (both ends are known; the rim moves
  up to 0.15). Dumps made before have the rim's motion cut at 0.08: their replays show a dent in it.
- Shading in place: a turning tube's highlight does not turn with its surface. `iclear` compares the two images at every
  moving texel of n along the motion and in place, `icurve` sums that over the surface around it;
  where in place fits clearly better, the colour is taken at the texel itself, the outline still moves.
- The searches of `icurve` and `iflow` (texels n hides) are made once per surface in a block of 4x4 texels and shared out
  over the group's threads, one direction each. The cost was waiting for texture reads that depend on each other in
  the few threads that had to search, not the number of reads.

`build\warptest.exe -replay <dir> -interp [-score <dir>] [-worldscale x] [-out <dir>] [-crop x y w h]` compares:
- `middle_*`: truth | 50/50 blend of pairs 0 and 2 (the floor) | pair 0 extrapolated | interpolated | interpolated
  with pair 2's field continued. Pair 1's image is the truth, its orientation the view (the head's translation is
  not taken out). "Fields 2 + 1" composes the motion 0 -> 2 from the fields of pairs 2 and 1, the chord the engine
  would give for a gap this long: the analogue of play (texels hidden in pair 1 have pair 2's motion continued; the
  share is printed). "Field 2 continued" scales pair 2's field to the gap and uses nothing of pair 1, but its
  half is where pair 2's texels truly were then: no chord error, so an optimistic bound. Both continue pair 0's
  field for what pair 2 hides. The gap is twice as long as in play, and the extrapolation bridges only one game
  frame. All are scored over the pixels both pairs see. A motion over 511 texels over the gap gets no mark.
  `-score <dir>` scores another method's `middle_left.png` / `middle_right.png` (source image size, seen from pair 1's
  eye) in the same way.
- `play01_*`, `play12_*`: first | extrapolated | interpolated | second at the headset frames' steps (no truth).
- f = 0 and f = 1 must be the two images exactly (the shader returns them as they are).

Result (reel crops, left eye, middle: mean error / pixels more than 30 off):

| dump | blend | extrapolated | fields 2 + 1 | field 2 continued |
|---|---|---|---|---|
| 202815 | 13.4 / 16.8% | 11.2 / 10.3% | 7.0 / 4.8% | 6.8 / 4.3% |
| 202730 | 23.2 / 26.5% | 14.0 / 12.4% | 6.5 / 3.9% | 5.8 / 2.6% |
| 202746 | 19.5 / 23.7% | 9.8 / 7.6% | 5.3 / 2.1% | 5.3 / 2.0% |
| 202709, steering wheel | 20.5 / 22.8% | 48.1 / 43.4% | 17.7 / 15.4% | 27.4 / 24.2% |
| 202700, steering wheel | 24.6 / 29.0% | 35.0 / 30.5% | 10.8 / 9.1% | 18.0 / 14.8% |

(The wheel turns 50 to 60 degrees over the doubled gap; "continued" is a guess along the tangent there. `warptest <out
dir> -wheel` compares a drawn wheel at 20, 40 and 60 degrees per game frame, steady, starting and stopping, with the
exact picture: 0.1 to 1.5 mean error, at most 1.2% of pixels more than 30 off; the 50/50 blend 4.3 to 7.3, up to 5.1%.
`-head`: only the head moves, past bars close by, where all motion is 0 and only the distance tells what hid what:
0.1 to 0.2 mean error, the blend 3.5 to 12.5.)

In the game (src/xr.cpp `PlanInterp`, `warp::InterpAt`; `warptest - -timeline` checks the timing without a game):
- Timeline: when n is due, its first headset frames show n-1 + 1/3, + 2/3, n at 30 fps, n-1 + 1/2, n at 45 fps (90 Hz).
  The world is shown N - 1 headset frames later than without (N: headset frames per game frame): 22 ms at 30 fps, 11 ms
  at 45, none at 90. f = 1 - (time n was rendered for + delay - display time) / (n's slot - n-1's slot), so a
  missed headset frame or a late pair skips ahead and the steps stay even. Without the frame lock the interval is the
  measured one, and what pairs are usually shown late by is added (smoothed). f = 1 is n's own image by the plain copy,
  once; then it is held until the next pair, never pushed on. f = 0 does not occur (n-1's own image was up before).
- Pose: every image is in n's eye view and submitted with n's render pose, predicted for the headset frame n is first
  shown at, as before: head latency does not change. The cab has no motion in that view and stays put.
- Staging sets: four instead of three (images, fields, depth). Pair n-1 is last read D + 2N - 2 headset frames after its
  game frame started (D: the frame lock's image age), and K sets are drawn over K N after it at the earliest: 4 do for
  D <= 2N + 1. The lock's limits for D stay those of three sets (3N - 1: within the bound for N <= 2, one over for
  N = 3, where the game frame's own time before its Present covers it; at N = 4 and more the oldest allowed pairs can lose their
  last steps). Should the game draw over n-1 anyway, n is shown
  plain from there on ("drawn over"); a set is never read after that: the choice, the recording and the submit are
  under the state lock, and each queue waits for the other's fence (the copy marks both pairs' sets as read).
  Video memory at 3048x2544 with 2032x1696 fields: 62 MB of images, 55 MB of fields, 83 MB for the passes' own
  textures (one set for both eyes), 28 MB of depth with submitDepth: 200 to 228 MB more.
- Shown plain, at once, with the reason in the 10 s lines: the first pair after a start, menu, camera cut, history reset or
  recentre and the one after it (n-1 has no field), pairs that are not successive game frames, the HUD changing
  between its layer and the eyes, fields of two sizes. Both eyes always go the same way.
- `  spacewarp interpolation:` in fs25vr.log (every 10 s): headset frames interpolated / the real frame / held / plain,
  and the GPU time. The frame lock lines' image age includes the N - 1; the controller's own line when it changes D,
  "first image age", does not (D alone: to the first image made from a pair).
- The screenshot key's warp dump: `frame` lines end in ` method <plain|extrapolated|interpolated> prev <p>`: f is then
  of the way from pair prev to pair (plain: f 1, the pair's own image; pair -1: it has no field). A first
  frame that is interpolated brings both its pairs into the dump (so with 2 pairs, DLAA, later ones may lack theirs). `worldScale` is in the header. `-replay` without
  `-interp` repeats such frames from both pairs.

The flecks, torn tines and smeared ground are mostly gone. Left: short dashes beside a sharp highlight on a dark
tube, ragged tine edges where a tine turns end-on within the frame, dotted outlines where a part has left a bright
background for a dark one. Cost (`-time`, RTX 5080, both eyes at 3048x2544 with 2032x1696 fields, the fastest of 300
runs): 1.0 ms (bars over the tube) to 1.4 ms (g1); on the dumps 1.1 ms (202815) to 1.5 ms (202709), of which 0.9 ms
are spent also when nothing moves; against 1.0 to 1.1 ms
for the extrapolation.
