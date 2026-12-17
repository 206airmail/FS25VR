# fs25vr: stereoscopic 6DOF VR for Farming Simulator 25

**Mod for Farming Simulator. Unofficial: not affiliated with or endorsed by GIANTS Software.**
Free and open source. Use at your own risk.

fs25vr turns Farming Simulator 25 into a real VR game through OpenXR. It works with SteamVR, Oculus/Meta, Windows Mixed Reality, Virtual Desktop and other runtimes.

- **True stereoscopic 3D.** Every eye is rendered from its own position with its own projection. It is not a depth effect and not a flat screen floating in front of you.
- **Full 6DOF head tracking.** Lean, duck and look around inside the cab. On foot, you turn with the mouse or stick and your head adds look, lean and crouch.
- **Smooth headset pacing.** The headset runs at its own refresh rate on a separate thread, so the game never waits for it. Each eye's image is shown with the exact head pose it was rendered from.
- **Synchronised eyes.** The simulation holds still between the left and right image of a pair, so moving vehicles and turning stay solid.
- **Comfortable menus.** Menus, the map and the shop appear on a flat screen in front of you, with a visible mouse pointer.
- **HUD on its own panel in VR** (both-eye rendering: fixed in front of you, Left Alt + R recentres it; `hudFollow` can make it follow your head; otherwise hidden, Left Alt + H toggles). Your desktop window stays usable and can be larger than your monitor.

## Requirements

- Farming Simulator 25 on Windows with the **DirectX 12** renderer (the default). Tested with v1.24.0.0, v1.20.0.0 and v1.5.0.1, including the official Steam exe.
- A PC VR headset and an OpenXR runtime set as active (for example SteamVR's OpenXR setting).

## Install

1. Download the latest release zip from https://github.com/nick10180/FS25VR/releases and unpack it anywhere.
2. Double-click **`INSTALL.bat`**. It finds the game through Steam, the Windows installed-programs list or Epic, and asks for the folder if it can't.
   - If Windows says *"Windows protected your PC"*, click **More info**, then **Run anyway**.
   - Or install manually: copy everything in `x64\` into `<game>\x64\` and `mod\FS25_VR.zip` into your mods folder. If you copy by hand, **unblock the DLLs** (see the [FAQ](#faq)).
3. Start the game with your headset connected. Enable **VR (OpenXR, stereoscopic 6DOF)** in the mod list when you load a savegame.

To uninstall, double-click **`UNINSTALL.bat`**, or delete `dinput8.dll`, `openxr_loader.dll` and `fs25vr.ini` from `<game>\x64` and remove the mod.

### Linux (Proton)

The mod runs under Proton (tested with GE-Proton 10 and Proton Experimental, WiVRn 26.9 with a Quest 3, AMD RX 9070 XT on CachyOS).

1. In the unpacked release, run `bash install.sh`. It finds the game through Steam's library folders (native or Flatpak Steam) and installs into `<game>/x64` and the mods folder inside the game's Proton prefix. `bash install.sh --uninstall` removes it again; `--help` lists the options.
   - Or by hand: copy everything in `x64/` into `<game>/x64/`, and `mod/FS25_VR.zip` into `steamapps/compatdata/2300320/pfx/drive_c/users/steamuser/Documents/My Games/FarmingSimulator2025/mods/`.
2. Set the game's Steam launch options so Wine loads the bridge instead of its own `dinput8` and the Steam runtime container sees your OpenXR runtime:
   ```
   WINEDLLOVERRIDES="dinput8=n,b" PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES=1 %command%
   ```
   Leave out `WINEDLLOVERRIDES` to play flat without the bridge loading at all.
3. Start the OpenXR runtime (e.g. the WiVRn server) and connect the headset before starting the game.
4. The render size needs nothing: the bridge sizes the game window for the headset by itself. (Older versions' `--auto-resolution` / `--resolution` set the game's resolution to the VR size: set it back to your monitor's in the game's display settings, or run `bash install.sh --uninstall` and install again, which restores the backed-up settings.)

With a streaming runtime such as WiVRn the headset only gets the stream's resolution: raise it in the WiVRn app on the headset before raising the render size.

### Recommended setup

- **Render size.** Nothing to set: the bridge sizes the game window for the headset by itself (from SteamVR's resolution setting). Keep the game's display settings for your monitor. If you ran `SET VR RESOLUTION.bat` with an older version (it is no longer shipped), set the game's resolution back to your monitor's in its display settings, or run `UNINSTALL.bat` and install again, which restores the backed-up settings.
- **In the game's graphics settings:** turn off **FSR3 frame generation**, **DLSS/DSR** and **motion blur**. Alternate-eye rendering confuses effects that blend across frames. Ambient occlusion and screen-space reflections work. (With `displayPlanes=4`, DLSS Super Resolution or DLAA can stay on: see `dlssStereo`.)
- **Frame rate.** Each eye updates at half the game's frame rate. Aim for at least your headset's refresh rate in game fps. The log reports the frame rate and GPU time every 10 seconds.

## Keys

| Key | Action |
|---|---|
| Left Alt + R | Recentre (sit or stand in your neutral position first) |
| Left Alt + V | VR camera on/off (flat screen in the headset) |
| Left Alt + F | Switch between VR and flat screen play while the game runs (see below) |
| Left Alt + H | HUD on/off in VR (by default on its own panel when both eyes render in one frame, with hudLayer=1 and presentLag=0; otherwise hidden) |
| Left Alt + J | Projection: centred (default) / exact off-centre |
| Left Alt + O | Ambient occlusion: game setting (default) / force SAO |
| Left Alt + P | VR screenshot: saves the next `screenshotFrames` (default 4) headset frames exactly as the headset gets them (both eyes at full resolution, spacewarp frames included; files named `frame<k>_<left/right>_<warped/plain>.png`, plus `hud.png` when the HUD was redrawn during the burst; in a menu, the menu screen; with spacewarp running also the data the warp read, `warp.txt` and `pair*`, for the offline replay, some 250 MB: docs/spacewarp.md) to `Documents\My Games\FarmingSimulator2025\fs25vr_shots\<date-time>\`. The log names the folder ("screenshot:"). Send these with `fs25vr.log` when reporting a VR rendering problem |
| Right Alt + Numpad 4 / 6 | Move your head position left / right (hold) |
| Right Alt + Numpad 8 / 2 | Move your head position forward / back (hold) |
| Right Alt + Numpad 9 / 3 | Move your head position up / down (hold) |
| Right Alt + Numpad 5 | Reset the head position offset |

All of these are game controls: change them under **Options > Controls**, in this mod's category. The defaults use Left Alt + a letter (the F keys open the game's debug views) and Right Alt + numpad (the plain numpad keys drive work lights and indicators).

**VR and flat screen (Left Alt + F).** VR off ends the headset session: the game then plays on the monitor as without the mod (normal camera and projection, HUD, frame limiter, mouse; the headset shows its own home). Pressing it again starts a new headset session and VR carries on. It works in a field, on foot and in a vehicle, but not while a menu is open (the key is a game control). It is local: in multiplayer only your own screen switches. The game window follows by itself: in VR it is a window at the headset's size (SteamVR's resolution setting, per eye; with `displayPlanes=4` both eyes side by side), shrunk to fit the monitor while the game renders at that size; on the flat screen it has your own display settings from the game's menu (its resolution; full screen and borderless are shown borderless on the monitor, windowed as a window, or borderless when that resolution does not fit the screen). A resolution changed in the game's menu applies at the next switch to the flat screen. So set the game's display settings for your monitor, not for the headset. The bridge makes the game start windowed whatever its settings (the only mode in which it follows the window's size) without changing them (the log says "display: windowed start: ..."). Changing SteamVR's resolution while the game runs is followed too (checked every 2 s; applied once the slider has stood still for 1 s; log "headset resolution changed"). The headset session starts once the game is at the VR size (or after 3 s). The menus and HUD keep the shape of the game's own resolution (the size it starts at); in VR the menu screen and HUD panels are given that shape, so nothing looks stretched. `flatDisplay` (in `fs25vr.ini`, or "Flat screen window" on the VR settings screen) picks the flat window: `0` the game's display settings (default), `1` borderless full screen, `2` a window filling the screen's work area; a change applies at the next switch (an old `flatWindow=2` is taken as `flatDisplay=2`). All of this needs `fitWindow=1` (the default). `startInVr=0` (in `fs25vr.ini`, or off on the VR settings screen) starts the game on the flat screen; the key then starts VR. The log says "VR mode: ..." for each step.

The head position offset is remembered separately for each vehicle's cab and for walking, in `Documents\My Games\FarmingSimulator2025\modSettings\FS25_VR.xml`. Use it to sit higher or further forward in a cab, or to fix your height on foot.

## Settings

Player settings (world scale, menu and HUD placement, `displayPlanes`, `dlssStereo`, `frameLock`, `syncEyes`, window and cursor options and the like) live in **`Documents\My Games\FarmingSimulator2025\modSettings\FS25_VR\settings.xml`**. The bridge creates it on the first start from `fs25vr.ini`, and from then on it wins over `fs25vr.ini` for these keys (the log says so when the two differ). Edit it with the game closed; changes apply at the next start. The in-game VR settings screen (Left Alt + S) writes the same file and applies most settings at once when you save; `hudLayer`, `fitWindow`, `syncEyes`, `displayPlanes`, `dlssStereo`, `startInVr`, `submitDepth`, `spacewarp`, `asyncSubmit`, `controllers`, `showControllers`, `pointerLayer` and `controllerModel` are marked "(restart)" and apply at the next start; the screen also has the foveation keys, `foveationDepthOnly` and `debugLog`, which apply at once (foveation itself still needs a restart to turn on from Off or to switch to eye-tracked). Debug and expert keys (`enabled`, `forceNoVsync`, `presentLag`, `profile`, `forceRender`, `debugEyeCant`, `deferPatches`, `dashboardHold`, `spacewarpDebug`, `spacewarpIsolate`, `spacewarpInterp`, `screenshotFrames`, `dlssPreset`, `aoProjectionFix`, `depthOfField`, `lensFlare`) stay in `<game>\x64\fs25vr.ini`; so does `profileDir`, for a game profile somewhere other than `Documents\My Games\FarmingSimulator2025`. The keys mean the same in both files; out-of-range values are clamped to the limits the bridge supports:

| Setting | Meaning |
|---|---|
| `symmetricFrustum` | 1 (default): each eye renders a centred frustum enclosing its field of view. The game's ambient occlusion assumes a centred projection, so with the exact off-centre frustum it differs between the eyes, unless the bridge corrects it (`aoProjectionFix=1` in `fs25vr.ini`, the default; XeGTAO only). On headsets with offset lenses this costs horizontal pixel density; use the recommended render size to compensate; 0 renders fewer pixels at the same sharpness. |
| `runtimeCentre` | 1 (default): the centre is the runtime's own (in SteamVR, the seated position you set there); the game does not recentre to where you are looking when it starts, and resetting the seated position in SteamVR while playing moves the centre to it. Left Alt + R still recentres to your head, until the game closes; switching VR off and on again (Left Alt + F) keeps the current centre. 0: the game recentres to your head when it starts. |
| `asyncSubmit` | 1 (default): the headset frame loop runs on its own thread |
| `controllers`, `showControllers` | Also on the VR settings screen (restart), both 1 by default. Hand controllers point at the menu screen and the HUD panels: the cursor follows the ray, the trigger is a left click, the grip a right click on the menu screen. On a HUD panel the grip holds it: move the controller to move the panel around you, push the thumbstick up or down to resize it; letting go saves the layout. The menu button is Esc. Moving the mouse pauses the pointer until you point again; with nothing hit, the mouse and keyboard work as always. `showControllers=0` hides the controllers and rays. `pointerLayer` (default 1) submits the controllers and rays as one quad layer per eye, composited like the panels so the rays stay on top of them; 0 uses a projection layer instead (some runtimes, SteamVR among them, may then draw the panels over the rays). `controllerModel` (default 1) draws the runtime's own models of the controllers in use, posed with their buttons and thumbsticks, when the runtime offers them (`XR_EXT_interaction_render_model`, e.g. SteamVR 2.18+; loaded in the background a moment after the session starts, the log names each model and which hand uses it); without them, or with 0, a simple built-in controller is drawn. Needs `asyncSubmit=1`. |
| `syncEyes`, `syncPhase` | Freeze the simulation on right-eye frames. If moving objects still look doubled, try `syncPhase=1`. |
| `eyeOrder` | Which eye is drawn on even frames (0 = left, default). If one eye shimmers or stutters and the other doesn't, try `eyeOrder=1`. |
| `worldScale` | >1 makes the world feel smaller |
| `menuDistance`, `menuSize` | The flat menu screen: distance (metres) and size (degrees across your view, default 66). The size is how big it looks; the distance only changes how far away it sits. `menuWidth` (metres) is the old key, used only when `menuSize` is not set (the size is then taken from that width at that distance). |
| `hudDistance`, `hudSize`, `hudHeight` | The HUD panel (`hudLayer`): distance (metres), size (degrees across your view, default 60.5; the height follows the game window's shape) and height above eye level (metres). `hudWidth` (metres) is the old key, used only when `hudSize` is not set. |
| `hudSplit` | Split HUD (default on): every part of the HUD is found automatically and gets its own panel: each game HUD display (input help, minimap, vehicle box, clock strip, notifications...) and the HUD each other mod draws. Everything else (and a part too big or with no stable name) stays on the centre panel; at most as many panels as the headset runtime allows layers (overlapping parts share one). Each panel's placement (degrees right / up from its spot in the flat HUD, and its scale) is kept per part in `modSettings\FS25_VR\hudLayout.xml`; moving and resizing them comes with controller support, the settings screen's "Reset HUD layout" puts them all back. The log lists the panels ("HUD panels: ..."). A mod's HUD is the part `<mod>.draw` (`#2`, `#3` for its separate groups). Mods that hook HUD drawing while their own script loads, and that load before FS25_VR, stay on the centre panel. Mod part keys changed to `<mod>.draw` (earlier ones were per class), so placements saved before apply once more after you move the parts again. |
| `curvedPanels` | 1 (default): the menu screen and the HUD's centre panel (the whole HUD with `hudSplit=0`) curve around you, so every point is at its distance; they keep their size in degrees. The HUD part panels stay flat, touching the curve. Needs `XR_KHR_composition_layer_cylinder` from the headset runtime (the log lists the runtime's extensions at startup); without it, or with 0, all panels are flat. |
| `fitWindow`, `clipMouse`, `showCursor` | Desktop window fitting, keeping the mouse in the window, pointer in the headset (menu screen, and the HUD panels when a dialog takes the mouse in 3D) |
| `presentLag` | Starting guess for frame latency; measured automatically at VR start |
| `displayPlanes` | Experimental, default 0 (off: nothing is hooked). Uses the engine's leftover multi-plane display path. 1 = probe: logs every call the engine makes to its display object, no visible change. 2 = renders two views (eyes 64 mm apart) side by side in one frame on the desktop window; turn the mod's VR camera off (Left Alt + V) and DLSS/FSR/XeSS off. 3 = as 2, with the second view's render origin also moved (try only if 2 shows the right half empty or wrong). **4 = headset: both eyes are rendered in one game frame** (each eye updates at the full frame rate, no simulation freeze). The bridge sizes the game window for it by itself (two eye widths side by side, from SteamVR's resolution); the desktop window shows both eyes. Works with TAA, DLSS Super Resolution and DLAA (see `dlssStereo`); needs FSR, XeSS and frame generation off: while any of them is on, eyes alternate as with 0. Also needs `asyncSubmit=1` (the default). |
| `dlssStereo` | With `displayPlanes=4`, default 2: DLSS Super Resolution or DLAA may stay on, and each eye gets its own DLSS history (the second eye runs on its own Streamline viewport; about twice the DLSS memory, a short hitch when DLSS starts; until the bridge has checked the engine on the first DLSS frame, the eyes alternate for a moment). 1 = test only: both eyes share one DLSS history (wrong image, "eErrorDuplicatedConstants" in the game log). 0 = DLSS/DLAA make the eyes alternate. The log reports DLSS calls per eye every 5 s ("dlss: last 5 s"). |
| `frameLock` | With `displayPlanes=4`, default `auto`: the game starts a frame just after every Nth headset refresh, and each image is shown a fixed number of refreshes after its frame started, so every image has the same age (no drifting of near objects) and the head pose is predicted for the refresh it is really shown at. `auto` picks N from how long the game's frames take (e.g. 45 or 30 fps at 90 Hz): it goes slower when frames keep coming late for several seconds, not for single hitches (with `spacewarp` up to 12% late frames are tolerated, without it 5%), below 30 fps only if frames really take longer than 33 ms, and faster again when the load leaves room (with `profile=1`, which measures the GPU time, within seconds; otherwise by trying; a rate that did not hold waits longer before the next try); 1-6 fixes N; 0 = off (the game runs as fast as it can). The log reports it every 10 s ("frame lock:"). If SteamVR halves the headset rate ("compositor: 45 headset frames/s" at 90 Hz), set its per-app throttling to a fixed 90 Hz. |
| `dashboardFps` | Default 15, live. While the SteamVR dashboard is open (the OpenXR session is visible but not focused) the game runs at most this many frames per second, so the GPU has room for the dashboard and neither lags; the headset keeps showing the newest image at its own rate. With the frame lock on, the game frame interval becomes at least the headset refreshes per capped frame (e.g. every 6th at 90 Hz for 15 fps) and the auto controller learns nothing from those frames, so the previous rate returns at once when the dashboard closes. With alternating eyes each eye gets half the cap. 0 = no cap. Needs `asyncSubmit=1` (the default). |
| `foveation`, `foveationInner`, `foveationOuter`, `foveationRate` | Foveated rendering, default 0 (off: nothing is hooked). The game's 3D scene is shaded at a coarser rate away from where you look, which saves GPU time; menus, the HUD, post-processing, DLSS output and the bridge's copies stay at full rate. Needs a GPU with variable rate shading tier 2 (NVIDIA RTX / GTX 16, AMD RX 6000 or newer, Intel Arc). 1 = fixed: around each eye's projection centre. 2 = eye-tracked: follows your gaze on headsets whose OpenXR runtime offers `XR_EXT_eye_gaze_interaction` and reports eye tracking (needs `asyncSubmit=1`); without it, and whenever the gaze is lost (e.g. a blink longer than a quarter second), fixed. Turning it on from 0 and switching to 2 take a game restart; 1/2/0 and the other keys apply when you save once it runs. `foveationInner` (default 0.6) is the full-rate radius and `foveationOuter` (1.0) where the coarsest ring starts, both in half eye-image heights from the centre; `foveationRate` 1 (default) = 2x1 then 2x2, 2 = 2x2 then 4x4. `foveationDepthOnly` (default 1) gives depth-only passes at a scene size (a depth prepass) the same rates, so alpha-tested grass and leaves match the colour pass; set 0 if vegetation shows speckles or holes. Passes whose viewport does not cover their whole target stay at full rate, and so, with `displayPlanes=4`, `dlssStereo` 1 or 2 and DLSS upscaling, does the output-sized one of two scene sizes (that rule is not applied in other modes). If the game uses variable rate shading itself, or runs a foveated pass on another queue, foveation turns itself off for the run. The log says what it found ("foveation: GPU variable rate shading tier", "OpenXR: eye gaze", "foveation: shading-rate image applied to ...", "depth-only", "viewport", "render passes") and every 10 s how many passes were foveated. The full-rate region covers both eyes' centres in one shading-rate image per scene target size (the engine's scene targets do not say which eye they are for). |
| `submitDepth` | Experimental, also on the VR settings screen (restart), default 0. 1 = each eye's scene depth goes to the headset runtime with its image (`XR_KHR_composition_layer_depth`, used only when the runtime lists it), so the runtime's reprojection (SteamVR Motion Smoothing and the like, when the game falls behind the headset) can move near and far things by their distance instead of shifting the whole image. The depth is the one the game hands to DLSS, so for now it needs `displayPlanes=4` with DLSS Super Resolution or DLAA on (`dlssStereo` 1 or 2) and `asyncSubmit=1`; with TAA, FSR or XeSS nothing changes. It is submitted at the DLSS render size (the runtime scales it to the eye image); the menu screen, the HUD panels and the controllers have none (with `hudLayer=0` the HUD is drawn into the eye images, so it gets the scene's depth and warps with it when the runtime reprojects). The log says what it found: "OpenXR: depth layers", "depth: plane N projection" (the depth convention read from the game's projection: reversed-Z, near and far), "OpenXR depth swapchain", "depth: eye depth" and "depth submitted". |
| `spacewarp` | App spacewarp, also on the VR settings screen (restart), default 2 (on). 2 = the headset shows each game frame moved to match the motion in between game frames: every eye image is warped to every headset frame with the motion vectors and depth the game hands DLSS, so the world moves smoothly in vehicles while the cab stays put (it replaces `turnReprojection`'s turn for the eyes). Needs `displayPlanes=4` with DLSS Super Resolution or DLAA on and `asyncSubmit=1`; without them (TAA, FSR, XeSS, another display mode) the eyes go to the headset plain by themselves, as with 0. While it warps, turn SteamVR Motion Smoothing off (without DLSS / DLAA, Motion Smoothing is still useful). 1 = test, set by hand in settings.xml (not offered on the screen): the vectors are only copied and summarized in the log every 10 s. Expert keys (fs25vr.ini only): `spacewarpDebug=1` shows the motion as colour, `spacewarpIsolate` 1 / 2 turns off the warp draw / the field pass. Details: [docs/spacewarp.md](docs/spacewarp.md). |
| `debugEyeCant` | Debug for `displayPlanes=4`, default 0: turns each eye outward by this many degrees (as on headsets with angled displays). The image must still look right, with less overlap between the eyes. |
| `screenshotFrames` | Expert (`fs25vr.ini` only), default 4 (1..16): headset frames saved per press of the VR screenshot key (Left Alt + P). At 90 Hz with a 45 fps game and spacewarp on, 4 holds two plain and two warped frames; without spacewarp only the frames with new eye images are saved. Each saved frame costs a GPU copy of both eyes into system memory on the headset's submit queue (a headset frame may be late during the burst); the PNG files are written on a background thread. The readback memory for the whole burst is taken at the press (about 2 x 4 bytes x the eye image's pixels per frame: some 200 MB at 4 frames of 2.5k x 2.5k eyes) and freed once the files are written. With spacewarp running, some 350 MB more at 3k x 2.5k eyes for the spacewarp data of three game frames. Needs `asyncSubmit=1` (the default). |
| `profile`, `debugLog` | Diagnostics: GPU timing, a per-frame CSV, verbose logging |

## How it works

| Part | Role |
|---|---|
| `dinput8.dll` (bridge) | A proxy DLL loaded by the game. It hooks the game's D3D12 swap chain, runs an OpenXR session on the game's own GPU device, copies each finished frame into the headset's eye images, and gives the Lua mod a small VR API. |
| `FS25_VR` mod | Every frame it asks the bridge which eye to draw. It then places the game camera at that eye's exact position and orientation, with that eye's field of view. |

Eyes are rendered alternately: one game frame per eye. Each image goes to the headset with the pose it was rendered from, and the OpenXR compositor re-aligns both eyes to your current head pose every refresh.

With `displayPlanes=4` (experimental) the game renders both eyes in one frame instead, through a multi-view display path the engine still contains: the mod places the camera between your eyes, and each eye's view adds that eye's own offset, rotation and field of view. The bridge copies each half of the frame to its eye.

## Known limitations

- **Each eye updates at half the game's frame rate.** Head motion is smooth because the runtime re-aligns each eye to your head, but world motion updates at the per-eye rate.
- **Effects that blend in the previous frame** may show artefacts, because the previous frame belongs to the other eye. Frame generation and DLSS/DSR are the known ones.
- **The desktop mirror shows no HUD** while the headset shows it on its own panel (or hides it).
- **Multiplayer:** works if the server has the mod, but has had little testing.
- **Game updates** can stop the bridge from finding the engine functions it needs. It then logs this and falls back to a flat screen; it won't crash.

## FAQ

### I can see the mod in the list in game, but it stays a flat screen and none of the keys (Left Alt + R, V, H…) respond

Windows has most likely **blocked the DLLs**. Files downloaded from the internet are marked *"This file came from another computer and might be blocked"*. On some PCs, Windows then refuses to let the game load `dinput8.dll` and `openxr_loader.dll`, because they are not digitally signed. The mod loads, but the part that does VR never starts.

To fix it, close the game and unblock both files:

1. Go to the game's `x64` folder (for example `...\steamapps\common\Farming Simulator 25\x64`).
2. Right-click **`dinput8.dll`** → **Properties**.
3. At the bottom of the **General** tab, tick **Unblock**, then click **OK**. If there is no Unblock box, the file isn't blocked.
4. Do the same for **`openxr_loader.dll`**.

Or do both at once from PowerShell:

```powershell
Get-ChildItem "D:\path\to\Farming Simulator 25\x64\dinput8.dll", "D:\path\to\Farming Simulator 25\x64\openxr_loader.dll" | Unblock-File
```

`INSTALL.bat` does this automatically from version 0.1.2. It mostly happens after copying the files by hand, or when unzipping with a tool that keeps the block mark.

### Windows Defender says `dinput8.dll` is "Trojan:Win32/Wacatac" (or another antivirus flags it)

That's a **false positive**. The `!ml` at the end of names like `Wacatac.C!ml` means it's a guess by Microsoft's machine-learning model, not a match against known malware. The model distrusts what every VR injector (and tools like ReShade) has to do: an unsigned DLL placed next to a game that hooks the game's graphics. Other engines on VirusTotal report it as clean. The source is fully open in this repository, and each release lists SHA-256 checksums so you can check your copy is the official one.

If Defender quarantined the file, VR won't start. To restore it: **Windows Security → Virus & threat protection → Protection history**, select the entry → **Actions → Restore**. Optionally, add an exclusion for the game's `x64` folder. You can also help by reporting it to Microsoft as incorrectly detected at https://www.microsoft.com/en-us/wdsi/filesubmission.

### How do I know whether the VR part is running?

Open `<game>\x64\fs25vr.log`. If the file doesn't exist at all, the DLL never loaded: it was blocked (see above) or isn't in the `x64` folder. If it exists, it lists each step: engine hooks found, swap chain, OpenXR runtime and session, frame rate and GPU time. The game's own `log.txt` should also contain `[FS25_VR] native bridge v1 connected`.

### Everything is a flat screen in the headset, but the keys work

The game shows menus, the map, the shop and loading screens on a flat screen on purpose. In a savegame, check that **VR (OpenXR, stereoscopic 6DOF)** is ticked in the mod list, and press **Left Alt + V** in case the VR camera was switched off.

### The image stutters or looks doubled when I turn or drive

Keep the game's frame rate high: ideally above your headset's refresh rate, since each eye updates at half the game's frame rate. Make sure frame generation (DLSS, XeSS or FSR), DLSS/DSR upscaling and motion blur are **off** (with `displayPlanes=4`, DLSS Super Resolution or DLAA may stay on). If moving objects still look doubled, set `syncPhase=1` in `fs25vr.ini`.

### The frame rate is low even though my PC is fast

Please send a performance log:

1. Open `<game>\x64\fs25vr.ini` in Notepad, change `profile=0` to `profile=1` and save.
2. Play in VR for 3–5 minutes, including a bit of driving.
3. Quit, then attach `fs25vr.log`, `fs25vr_profile.csv` and `fs25vr_compositor.csv` (all in the `x64` folder) to an [issue](https://github.com/nick10180/FS25VR/issues).
4. Set `profile=0` again afterwards.

The log shows where each frame's time goes: game CPU, GPU, waiting, and every call into SteamVR or your headset's runtime.

### Is the DLL safe?

The full source code is in this repository, and every release lists SHA-256 checksums (`SHA256SUMS.txt` in the zip). It does not modify any game files. Deleting the three files from the `x64` folder removes it completely.

### Something else is wrong

Open an [issue](https://github.com/nick10180/FS25VR/issues) and attach `<game>\x64\fs25vr.log`.

## Building from source

Requirements: Visual Studio 2022 or later (C++ desktop workload), CMake 3.20+, Ninja.

1. Download the OpenXR SDK loader package (`openxr_loader_windows-<ver>.zip` from https://github.com/KhronosGroup/OpenXR-SDK-Source/releases; 1.1.x or newer, since the bridge requests OpenXR 1.1) and unpack it into `third_party/openxr/`.
2. Run `build.bat` (edit the `vcvars64.bat` path inside it for your Visual Studio). The output is `build/dinput8.dll`.
3. `install.ps1` installs from the build. `package.ps1` creates `release/fs25vr-<version>.zip` with SHA-256 checksums.

### Cross build on Linux (llvm-mingw)

1. Install llvm-mingw and CMake. Copy the OpenXR headers to `third_party/openxr/include/openxr/`.
2. Copy a release's `openxr_loader.dll` to `third_party/openxr/x64/bin/` (`install.sh` installs it from there) and create an import library from it: list its exports in `third_party/openxr/mingw/openxr_loader.def` (`LIBRARY openxr_loader.dll`, `EXPORTS`, one name per line, e.g. from `llvm-readobj --coff-exports`) and run `llvm-dlltool -m i386:x86-64 -d openxr_loader.def -l libopenxr_loader.a` in that folder.
3. `cmake -S . -B build-mingw -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-toolchain.cmake -DCMAKE_BUILD_TYPE=Release && cmake --build build-mingw`. The output is `build-mingw/dinput8.dll`.

## License

fs25vr is released under the MIT License (see `LICENSE`). The OpenXR loader is Apache-2.0 (see `THIRD_PARTY_NOTICES.md`). This project contains no Farming Simulator or GIANTS Engine code or assets, and it does not modify game files on disk.
