--
-- FS25_VR - in-game settings screen (Left Alt + S, rebindable: FS25VR_SETTINGS)
--
-- Shows the bridge's player settings from modSettings/FS25_VR/settings.xml and writes them back.
-- The bridge reads that file when the game starts. Save also applies the changed settings the bridge
-- can change while the game runs (api.liveSettings / api.applySetting); the others are marked
-- "(restart)" and apply at the next start. With an older bridge (no applySetting) all need a restart.
-- The file format is the bridge's (src/config.cpp WriteSettings):
--   <fs25vr version="1"> <setting key="worldScale" value="1.0" /> ... </fs25vr>
-- Keys, kinds and limits mirror kKeys in src/config.cpp (player = true), defaults src/config.h.
--
-- Starting value of each key: the file's (if present and valid), else the value the bridge started
-- with (api.startSettings: fs25vr.ini for keys the file lacks), else the built-in default. Keys the
-- player did not change are written back with their original text.
--

VRSettingsScreen = {}
local VRSettingsScreen_mt = Class(VRSettingsScreen, ScreenElement)

VRSettingsScreen.GUI_NAME = "VRSettingsScreen"
-- row backgrounds, as SettingsScreen.COLOR_ALTERNATING
VRSettingsScreen.COLOR_ALTERNATING = {[true] = {0.02956, 0.02956, 0.02956, 0.6}, [false] = {0.02956, 0.02956, 0.02956, 0.2}}
-- Fallback path (an older bridge without api.settingsPath): the bridge uses modSettings\FS25_VR\,
-- whatever the mod's zip is called. With profileDir in fs25vr.ini only api.settingsPath() is right.
VRSettingsScreen.DEFAULT_FILE = (g_modSettingsDirectory or (getUserProfileAppPath() .. "modSettings/")) .. "FS25_VR/settings.xml"

-- File order (= kKeys order). kind: float, int (trunc + clamp), parity (0/1), bool, lock (auto|0-6).
-- lo/hi: the bridge's limits. Floats: from/to/step/dec are the screen's preset steps.
-- Enums: values (in screen order) and value text ids.
VRSettingsScreen.SETTINGS = {
    {key = "worldScale", kind = "float", def = 1.0, lo = 0.02, hi = 100, from = 0.5, to = 2.0, step = 0.05, dec = 2, unit = ""},
    {key = "menuDistance", kind = "float", def = 2.0, lo = 0.2, hi = 20, from = 0.5, to = 5.0, step = 0.1, dec = 1, unit = " m"},
    {key = "menuSize", kind = "float", def = 66, lo = 20, hi = 150, from = 30, to = 120, step = 5, dec = 0, unit = "°"},
    {key = "curvedPanels", kind = "bool", def = 1},
    {key = "hudLayer", kind = "bool", def = 1},
    {key = "hudFollow", kind = "int", def = 0, lo = 0, hi = 2, values = {0, 1, 2}, names = {"follow0", "follow1", "follow2"}},
    {key = "hudFollowAngle", kind = "float", def = 40, lo = 5, hi = 170, from = 10, to = 120, step = 5, dec = 0, unit = "°"},
    {key = "hudDistance", kind = "float", def = 1.2, lo = 0.2, hi = 20, from = 0.3, to = 5.0, step = 0.1, dec = 1, unit = " m"},
    {key = "hudSize", kind = "float", def = 60.5, lo = 10, hi = 120, from = 20, to = 100, step = 5, dec = 0, unit = "°"},
    {key = "hudHeight", kind = "float", def = -0.1, lo = -10, hi = 10, from = -1.0, to = 1.0, step = 0.05, dec = 2, unit = " m"},
    {key = "hudSplit", kind = "bool", def = 1},
    {key = "fitWindow", kind = "bool", def = 1},
    {key = "syncEyes", kind = "bool", def = 1},
    {key = "syncPhase", kind = "parity", def = 0, values = {0, 1}, names = {"phase0", "phase1"}},
    {key = "eyeOrder", kind = "parity", def = 0, values = {0, 1}, names = {"order0", "order1"}},
    {key = "symmetricFrustum", kind = "bool", def = 1},
    {key = "runtimeCentre", kind = "bool", def = 1},
    {key = "clipMouse", kind = "bool", def = 1},
    {key = "showCursor", kind = "bool", def = 1},
    {key = "turnReprojection", kind = "int", def = 1, lo = 0, hi = 2, values = {0, 1, 2}, names = {"turn0", "turn1", "turn2"}},
    {key = "displayPlanes", kind = "int", def = 0, lo = 0, hi = 4, values = {0, 4, 1, 2, 3},
        names = {"planes0", "planes4", "planes1", "planes2", "planes3"}},
    {key = "dlssStereo", kind = "int", def = 2, lo = 0, hi = 2, values = {2, 0, 1}, names = {"dlss2", "dlss0", "dlss1"}},
    {key = "frameLock", kind = "lock", def = -1, lo = 0, hi = 6, values = {-1, 0, 1, 2, 3, 4, 5, 6},
        names = {"lockAuto", "lockOff", "lock1", "lock2", "lock3", "lock4", "lock5", "lock6"}},
    {key = "dashboardFps", kind = "int", def = 15, lo = 0, hi = 90, values = {0, 10, 15, 20, 30},
        names = {"dash0", "dash10", "dash15", "dash20", "dash30"}, offGrid = " fps"},
    {key = "foveation", kind = "int", def = 0, lo = 0, hi = 2, values = {0, 1, 2}, names = {"fov0", "fov1", "fov2"}},
    {key = "foveationInner", kind = "float", def = 0.6, lo = 0.1, hi = 2.0, from = 0.2, to = 1.5, step = 0.1, dec = 1, unit = ""},
    {key = "foveationOuter", kind = "float", def = 1.0, lo = 0.1, hi = 3.0, from = 0.4, to = 2.5, step = 0.1, dec = 1, unit = ""},
    {key = "foveationRate", kind = "int", def = 1, lo = 1, hi = 2, values = {1, 2}, names = {"rate1", "rate2"}},
    {key = "foveationDepthOnly", kind = "bool", def = 1},
    {key = "asyncSubmit", kind = "bool", def = 1},
    {key = "controllers", kind = "bool", def = 1},
    {key = "showControllers", kind = "bool", def = 1},
    {key = "pointerLayer", kind = "int", def = 1, lo = 0, hi = 1, values = {1, 0}, names = {"pointer1", "pointer0"}},
    {key = "controllerModel", kind = "bool", def = 1},
    {key = "submitDepth", kind = "bool", def = 0},
    -- 1 (motion vectors logged only) is a test value set by hand in settings.xml: not offered, shown as "1 (test)" when set
    {key = "spacewarp", kind = "int", def = 2, lo = 0, hi = 2, values = {0, 2}, names = {"sw0", "sw2"}, offGrid = " (test)"},
    {key = "startInVr", kind = "bool", def = 1},
    {key = "flatDisplay", kind = "int", def = 0, lo = 0, hi = 2, values = {0, 1, 2}, names = {"flat0", "flat1", "flat2"}},
    {key = "debugLog", kind = "bool", def = 0},
}
-- Old keys the bridge still reads to migrate (the width in metres, now derived from the size and the
-- distance): dropped from the file on Save, so it never holds a size and a width that disagree.
VRSettingsScreen.OLD_KEYS = {menuwidth = true, hudwidth = true}
-- Keys added to the screen after the first bridge with settings.xml: an older bridge lacks them
VRSettingsScreen.NEWER_KEYS = {foveationInner = true, foveationOuter = true, foveationRate = true, foveationDepthOnly = true,
    asyncSubmit = true, controllers = true, showControllers = true, pointerLayer = true, controllerModel = true,
    submitDepth = true, startInVr = true, flatDisplay = true, runtimeCentre = true, debugLog = true, dashboardFps = true,
    spacewarp = true}
VRSettingsScreen.BY_KEY = {}
for _, s in ipairs(VRSettingsScreen.SETTINGS) do
    VRSettingsScreen.BY_KEY[s.key] = s
end

-- English, with German where available (fallback: English)
VRSettingsScreen.TEXTS = {
    en = {
        title = "VR settings",
        note = "These are the VR bridge's player settings (settings.xml in modSettings/FS25_VR). The bridge reads them when the game starts: saved changes apply after a restart of the game.",
        noteNew = "settings.xml does not exist yet: the defaults are shown, and saving creates the file. Until then the bridge uses fs25vr.ini.",
        save = "Save", reset = "Reset to defaults", back = "Back",
        saved = "Saved: restart the game to apply",
        noteLive = "These are the VR bridge's player settings (settings.xml in modSettings/FS25_VR). Saving applies them at once, except the ones marked (restart): those apply after a restart of the game.",
        savedLive = "Saved and applied",
        savedRestart = "Saved. Applied now; restart needed for: %s",
        restartSuffix = " (restart)",
        tipRestart = "Needs a restart of the game.",
        unsaved = "Unsaved changes",
        resetDone = "Defaults filled in (not saved yet)",
        resetHud = "Reset HUD layout",
        resetHudText = "Put every HUD panel back to its place in the flat HUD, at its normal size?",
        resetHudDone = "HUD layout reset",
        resetHudFailed = "Could not reset the HUD layout (see log)",
        saveFailed = "Could not save settings.xml (see log)",
        readFailed = "settings.xml could not be read: not saving over it. Fix or delete the file.",
        discardTitle = "VR settings",
        discardText = "Discard the unsaved changes?",
        on = "On", off = "Off",
        header_view = "View", header_menu = "Menu screen", header_hud = "HUD",
        header_rendering = "Rendering", header_window = "Window",
        header_controllers = "Controllers", header_advanced = "Advanced",
        rate1 = "Medium (2x1, then 2x2)", rate2 = "Strong (2x2, then 4x4)",
        pointer1 = "One panel per eye", pointer0 = "Projection layer",
        flat0 = "The game's display settings", flat1 = "Full screen (borderless)", flat2 = "Window (fills the screen)",
        follow0 = "Fixed", follow1 = "On head", follow2 = "Lazy follow",
        phase0 = "Normal", phase1 = "Other frame",
        order0 = "Left eye first", order1 = "Right eye first",
        sw0 = "Off", sw2 = "On",
        turn0 = "Off", turn1 = "On foot", turn2 = "On foot and in vehicles",
        planes0 = "Alternating eyes", planes4 = "Both eyes in one frame", planes1 = "Debug 1: probe",
        planes2 = "Debug 2: two views", planes3 = "Debug 3: two views, origin",
        dlss0 = "Off (eyes alternate)", dlss1 = "Shared (test only)", dlss2 = "Per eye",
        fov0 = "Off", fov1 = "Fixed", fov2 = "Eye-tracked",
        lockAuto = "Auto", lockOff = "Off", lock1 = "Every refresh", lock2 = "Every 2nd refresh",
        lock3 = "Every 3rd refresh", lock4 = "Every 4th refresh", lock5 = "Every 5th refresh", lock6 = "Every 6th refresh",
        dash0 = "Off", dash10 = "10 fps", dash15 = "15 fps", dash20 = "20 fps", dash30 = "30 fps",
        label_worldScale = "World scale",
        tip_worldScale = "Above 1 the world feels smaller, below 1 bigger. Default 1.00.",
        label_symmetricFrustum = "Centred projection",
        tip_symmetricFrustum = "On (default): each eye renders a centred view enclosing its field of view; the game's ambient occlusion needs this. Off: the exact off-centre view. Left Alt + J switches while playing.",
        label_runtimeCentre = "Use the SteamVR centre",
        tip_runtimeCentre = "On (default): the game uses the centre you set in SteamVR (seated position) and does not recentre to where you look when it starts. Left Alt + R still recentres to your head, until the game closes. Off: the game recentres to your head when it starts.",
        label_menuDistance = "Menu screen distance",
        tip_menuDistance = "How far the flat screen for menus, the map and loading screens is in front of you. Default 2.0 m.",
        label_menuSize = "Menu screen size",
        tip_menuSize = "How big the flat menu screen looks: the angle it spans across your view. Its distance only changes how far away it sits. Default 66°.",
        label_curvedPanels = "Curved panels",
        tip_curvedPanels = "On (default): the menu screen and the HUD's centre panel curve around you, so every point is at the set distance and the edges face you. The small HUD element panels stay flat. Off, or when the headset runtime cannot show curved panels: flat panels.",
        label_hudLayer = "HUD on its own panel",
        tip_hudLayer = "With both eyes in one frame: the game HUD is shown on its own panel in front of you instead of inside each eye's image. Default on.",
        label_hudFollow = "HUD panel placement",
        tip_hudFollow = "Fixed (default): in front of the recentred position (Left Alt + R). On head: moves with your head. Lazy follow: stays until you look further away than the follow angle, then turns after you.",
        label_hudFollowAngle = "HUD follow angle",
        tip_hudFollowAngle = "Lazy follow: how far you can look away before the HUD panel turns after you. Default 40°.",
        label_hudDistance = "HUD distance",
        tip_hudDistance = "Distance of the HUD panel in front of the recentred head position. Default 1.2 m.",
        label_hudSize = "HUD size",
        tip_hudSize = "How big the HUD panel looks: the angle it spans across your view (its height follows the game window's aspect). Its distance only changes how far away it sits. Default 60.5°.",
        label_hudHeight = "HUD height",
        tip_hudHeight = "Height of the HUD panel; negative is below eye level. Default -0.10 m.",
        label_hudSplit = "Split HUD panels",
        tip_hudSplit = "On (default): each part of the HUD (input help, minimap, vehicle box, clock, notifications, and the HUD of other mods) gets its own panel; everything else stays on the centre panel. Off: one HUD panel.",
        label_displayPlanes = "Display mode",
        tip_displayPlanes = "Alternating eyes (default): one eye per game frame. Both eyes in one frame: each eye at the full frame rate; set the game resolution to two eye widths side by side, FSR, XeSS and frame generation off. Debug modes 1-3 are for testing only.",
        label_dlssStereo = "DLSS with both eyes",
        tip_dlssStereo = "Both eyes in one frame with DLSS or DLAA on. Per eye (default): each eye keeps its own DLSS history (about twice the DLSS memory). Shared: test only, wrong image. Off: DLSS makes the eyes alternate.",
        label_frameLock = "Frame lock",
        tip_frameLock = "Both eyes in one frame: a game frame starts after every Nth headset refresh, so every image has the same age. Auto (default) picks N from how the game keeps up; Off lets the game run as fast as it can.",
        label_dashboardFps = "Game fps with SteamVR dashboard",
        tip_dashboardFps = "While the SteamVR dashboard is open the game runs at most this many frames per second, so the dashboard and the game do not lag; the headset keeps showing the newest image. Normal speed returns when the dashboard closes. Default 15 fps. Off: no limit.",
        label_foveation = "Foveated rendering",
        tip_foveation = "Shades the 3D scene at a lower rate away from where you look, for more fps (needs a GPU with variable rate shading tier 2). Fixed: around each eye's lens centre. Eye-tracked: follows your gaze on headsets with eye tracking, fixed while the gaze is lost. Off (default): nothing changes. Turning it on from Off, or switching to eye-tracked, takes a game restart (the save message says so).",
        label_turnReprojection = "Turn smoothing",
        tip_turnReprojection = "The headset smooths turning the view (mouse or stick) between game frames. Default: on foot.",
        label_syncEyes = "Freeze simulation between eyes",
        tip_syncEyes = "Alternating eyes: the simulation is frozen on second-eye frames, so both eyes see the same moment. Default on.",
        label_syncPhase = "Freeze phase",
        tip_syncPhase = "If moving objects still look doubled with the freeze on, try the other frame.",
        label_eyeOrder = "Eye order",
        tip_eyeOrder = "Which eye is drawn on even frames. If one eye shimmers or stutters and the other does not, try the other order.",
        label_fitWindow = "Fit window to the screen",
        tip_fitWindow = "Shrink a game window taller than the desktop screen; the game keeps rendering at full size. Default on.",
        label_clipMouse = "Keep the mouse in the window",
        tip_clipMouse = "Keep the cursor inside the game window while it has focus. Default on.",
        label_showCursor = "Mouse pointer in the headset",
        tip_showCursor = "Draw the mouse pointer into the headset image: on the menu screen, and on the HUD panels when a dialog takes the mouse in 3D (NPC conversations). Default on.",
        label_foveationInner = "Foveation full-rate radius",
        tip_foveationInner = "Foveated rendering: the radius around the lens centre that is shaded at full rate, in half eye-image heights. Default 0.6.",
        label_foveationOuter = "Foveation outer radius",
        tip_foveationOuter = "Foveated rendering: where the coarsest ring starts, in half eye-image heights. Default 1.0.",
        label_foveationRate = "Foveation strength",
        tip_foveationRate = "Foveated rendering: Medium (default) shades the middle ring 2x1 and the outer ring 2x2. Strong: 2x2 and 4x4 (2x2 if the GPU lacks 4x4).",
        label_foveationDepthOnly = "Foveation in depth passes",
        tip_foveationDepthOnly = "Foveated rendering: depth-only passes (a depth prepass) get the same rates as the colour pass. Turn off if grass or leaves show speckles or holes. Default on.",
        label_controllers = "Hand controllers",
        tip_controllers = "The hand controllers point at the menu and HUD panels and click. Needs Async submit. Default on.",
        label_showControllers = "Show controllers",
        tip_showControllers = "Draw the controllers and their rays in the headset. Default on.",
        label_pointerLayer = "Controller layer",
        tip_pointerLayer = "One panel per eye (default) draws the controllers like the menu and HUD panels. Projection layer is the older way; use it if the controllers look wrong.",
        label_controllerModel = "Runtime controller models",
        tip_controllerModel = "Draw the headset runtime's own controller models when it has them. Off: the built-in shape. Default on.",
        label_asyncSubmit = "Async submit",
        tip_asyncSubmit = "The headset frame loop runs on its own thread, so the game never waits for it. Needed for the controllers, Both eyes in one frame, Submit depth and eye-tracked foveation. Default on.",
        label_submitDepth = "Submit depth to the headset",
        tip_submitDepth = "Send each eye's scene depth to the headset runtime for the runtime's reprojection (SteamVR Motion Smoothing and the like). Needs Display mode: Both eyes in one frame with DLSS or DLAA, and Async submit on. Default off.",
        label_spacewarp = "Spacewarp",
        tip_spacewarp = "The headset shows the game's frames moved to match motion in between game frames (uses the game's DLSS/DLAA motion vectors). Needs DLSS or DLAA with Display mode: Both eyes in one frame, and Async submit on; without them the headset shows the plain frames. While it works, turn SteamVR Motion Smoothing off. Default on.",
        label_startInVr = "Start in VR",
        tip_startInVr = "On (default): the game starts in VR. Off: it starts on the flat screen. Left Alt + F switches between the two while playing.",
        label_flatDisplay = "Flat screen window",
        tip_flatDisplay = "How the game looks while VR is off (Left Alt + F). Default: the game's own display settings (resolution, full screen or window). In VR the bridge runs the game in a window at the headset's resolution (SteamVR's setting) by itself, so set the game's display settings for your monitor. Full screen is shown borderless. A change applies at the next switch.",
        label_debugLog = "Detailed log",
        tip_debugLog = "Write extra per-frame detail to the log. For bug reports only; it makes the log large. Default off.",
    },
    de = {
        title = "VR-Einstellungen",
        note = "Die Spielereinstellungen der VR-Bridge (settings.xml in modSettings/FS25_VR). Die Bridge liest sie beim Spielstart: gespeicherte Änderungen gelten nach einem Neustart des Spiels.",
        noteNew = "settings.xml gibt es noch nicht: angezeigt werden die Standardwerte, Speichern legt die Datei an. Bis dahin nutzt die Bridge fs25vr.ini.",
        save = "Speichern", reset = "Standardwerte", back = "Zurück",
        saved = "Gespeichert: Spiel neu starten, um sie anzuwenden",
        noteLive = "Die Spielereinstellungen der VR-Bridge (settings.xml in modSettings/FS25_VR). Speichern wendet sie sofort an, außer den mit (Neustart) markierten: diese gelten nach einem Neustart des Spiels.",
        savedLive = "Gespeichert und angewendet",
        savedRestart = "Gespeichert. Sofort angewendet; Neustart nötig für: %s",
        restartSuffix = " (Neustart)",
        tipRestart = "Gilt erst nach einem Neustart des Spiels.",
        unsaved = "Ungespeicherte Änderungen",
        resetDone = "Standardwerte eingetragen (noch nicht gespeichert)",
        resetHud = "HUD-Anordnung zurücksetzen",
        resetHudText = "Alle HUD-Flächen an ihren Platz im flachen HUD und auf ihre normale Größe zurücksetzen?",
        resetHudDone = "HUD-Anordnung zurückgesetzt",
        resetHudFailed = "HUD-Anordnung konnte nicht zurückgesetzt werden (siehe Log)",
        saveFailed = "settings.xml konnte nicht gespeichert werden (siehe Log)",
        readFailed = "settings.xml ist nicht lesbar: wird nicht überschrieben. Datei reparieren oder löschen.",
        discardTitle = "VR-Einstellungen",
        discardText = "Ungespeicherte Änderungen verwerfen?",
        on = "An", off = "Aus",
        header_view = "Ansicht", header_menu = "Menübildschirm", header_hud = "HUD",
        header_rendering = "Darstellung", header_window = "Fenster",
        header_controllers = "Controller", header_advanced = "Erweitert",
        rate1 = "Mittel (2x1, dann 2x2)", rate2 = "Stark (2x2, dann 4x4)",
        pointer1 = "Eine Fläche pro Auge", pointer0 = "Projektionsebene",
        flat0 = "Anzeigeeinstellungen des Spiels", flat1 = "Vollbild (randlos)", flat2 = "Fenster (füllt den Bildschirm)",
        follow0 = "Fest", follow1 = "Am Kopf", follow2 = "Folgt träge",
        phase0 = "Normal", phase1 = "Anderes Bild",
        order0 = "Linkes Auge zuerst", order1 = "Rechtes Auge zuerst",
        sw0 = "Aus", sw2 = "An",
        turn0 = "Aus", turn1 = "Zu Fuß", turn2 = "Zu Fuß und in Fahrzeugen",
        planes0 = "Augen abwechselnd", planes4 = "Beide Augen in einem Bild",
        dlss0 = "Aus (Augen abwechselnd)", dlss1 = "Geteilt (nur Test)", dlss2 = "Pro Auge",
        fov0 = "Aus", fov1 = "Fest", fov2 = "Blickgesteuert",
        lockAuto = "Auto", lockOff = "Aus",
        dash0 = "Aus",
        label_worldScale = "Weltmaßstab",
        label_symmetricFrustum = "Zentrierte Projektion",
        label_runtimeCentre = "SteamVR-Zentrum nutzen",
        label_menuDistance = "Abstand Menübildschirm",
        label_menuSize = "Größe Menübildschirm",
        tip_menuSize = "Wie groß der Menübildschirm wirkt: der Winkel, den er in deinem Blickfeld einnimmt. Der Abstand ändert nur, wie weit weg er steht. Standard 66°.",
        label_curvedPanels = "Gebogene Flächen",
        tip_curvedPanels = "An (Standard): der Menübildschirm und die mittlere HUD-Fläche sind um dich herum gebogen, jeder Punkt hat den eingestellten Abstand und die Ränder zeigen zu dir. Die kleinen HUD-Elementflächen bleiben flach. Aus, oder wenn die Headset-Laufzeit keine gebogenen Flächen anzeigen kann: flache Flächen.",
        label_hudLayer = "HUD auf eigener Fläche",
        label_hudFollow = "Position der HUD-Fläche",
        label_hudFollowAngle = "HUD-Folgewinkel",
        label_hudDistance = "HUD-Abstand",
        label_hudSize = "HUD-Größe",
        tip_hudSize = "Wie groß die HUD-Fläche wirkt: der Winkel, den sie in deinem Blickfeld einnimmt (die Höhe folgt dem Seitenverhältnis des Spielfensters). Der Abstand ändert nur, wie weit weg sie steht. Standard 60,5°.",
        label_hudHeight = "HUD-Höhe",
        label_hudSplit = "HUD-Flächen aufteilen",
        label_displayPlanes = "Darstellungsmodus",
        label_dlssStereo = "DLSS mit beiden Augen",
        label_frameLock = "Bildtakt-Kopplung",
        label_dashboardFps = "Spiel-fps bei SteamVR-Dashboard",
        tip_dashboardFps = "Solange das SteamVR-Dashboard offen ist, läuft das Spiel mit höchstens so vielen Bildern pro Sekunde, damit Dashboard und Spiel nicht ruckeln; das Headset zeigt weiter das neueste Bild. Schließt das Dashboard, läuft das Spiel wieder normal. Standard 15 fps. Aus: keine Grenze.",
        label_foveation = "Foveated Rendering",
        tip_foveation = "Berechnet die 3D-Szene abseits deines Blickpunkts mit geringerer Schattierungsrate, für mehr fps (braucht eine GPU mit Variable Rate Shading Tier 2). Fest: um die Linsenmitte jedes Auges. Blickgesteuert: folgt deinem Blick bei Headsets mit Eye-Tracking, fest solange der Blick nicht erfasst wird. Aus (Standard): nichts ändert sich. Einschalten aus Aus oder Wechsel zu blickgesteuert braucht einen Neustart des Spiels (die Meldung beim Speichern sagt es).",
        label_turnReprojection = "Drehungen glätten",
        label_syncEyes = "Simulation zwischen den Augen anhalten",
        label_syncPhase = "Phase des Anhaltens",
        label_eyeOrder = "Augenreihenfolge",
        label_fitWindow = "Fenster an Bildschirm anpassen",
        label_clipMouse = "Maus im Fenster halten",
        label_showCursor = "Mauszeiger im Headset",
        label_foveationInner = "Foveation: Vollrate-Radius",
        label_foveationOuter = "Foveation: äußerer Radius",
        label_foveationRate = "Foveation-Stärke",
        label_foveationDepthOnly = "Foveation in Tiefenpässen",
        label_controllers = "Handcontroller",
        label_showControllers = "Controller anzeigen",
        label_pointerLayer = "Controller-Ebene",
        label_controllerModel = "Controller-Modelle der Laufzeit",
        label_asyncSubmit = "Asynchrones Senden",
        label_submitDepth = "Tiefe an das Headset senden",
        label_spacewarp = "Spacewarp",
        tip_spacewarp = "Das Headset zeigt die Bilder des Spiels so verschoben, dass sie der Bewegung zwischen zwei Spielbildern folgen (nutzt die Bewegungsvektoren von DLSS/DLAA). Braucht DLSS oder DLAA mit Darstellungsmodus: Beide Augen in einem Bild, und Asynchrones Senden an; sonst zeigt das Headset die Bilder unverändert. Solange es wirkt, SteamVR Motion Smoothing ausschalten. Standard an.",
        label_startInVr = "In VR starten",
        label_flatDisplay = "Fenster ohne VR",
        label_debugLog = "Ausführliches Log",
    },
}

local function log(fmt, ...)
    print(string.format("[FS25_VR] " .. fmt, ...))
end

local function text(id)
    local de = g_languageShort == "de" and VRSettingsScreen.TEXTS.de[id] or nil
    return de or VRSettingsScreen.TEXTS.en[id] or id
end

local function trim(s)
    return (string.gsub(s, "^%s*(.-)%s*$", "%1"))
end

local function round(v, dec)
    return tonumber(string.format("%." .. dec .. "f", v))
end

-- A value from the file as the bridge parses it (src/config.cpp Parse); nil if not valid.
local function parseValue(s, raw)
    if raw == nil then
        return nil
    end
    local t = trim((string.gsub(raw, "[;#].*$", "")))
    if t == "" then
        return nil
    end
    local lower = string.lower(t)
    if s.kind == "lock" and lower == "auto" then
        return -1
    end
    if s.kind == "bool" and (lower == "true" or lower == "false") then
        return lower == "true" and 1 or 0
    end
    local v = tonumber(t)
    if v == nil or v ~= v or v == math.huge or v == -math.huge then
        return nil
    end
    local function trunc(x)
        return x < 0 and math.ceil(x) or math.floor(x)
    end
    if s.kind == "bool" then
        return v ~= 0 and 1 or 0
    elseif s.kind == "parity" then
        return trunc(math.abs(v)) % 2
    elseif s.kind == "int" or s.kind == "lock" then
        return math.max(s.lo, math.min(s.hi, trunc(v)))
    end
    return math.max(s.lo, math.min(s.hi, v))
end

-- A value as written to the file: floats with few decimals, bools 1/0, frameLock auto or N.
local function formatValue(s, v)
    if s.kind == "float" then
        local str = string.format("%.3f", v)
        str = string.gsub(str, "0+$", "")
        str = string.gsub(str, "%.$", ".0")
        if str == "-0.0" then
            str = "0.0"
        end
        return str
    elseif s.kind == "lock" and v < 0 then
        return "auto"
    end
    return string.format("%d", v)
end

-- api: the bridge's Lua API table (optional settingsPath, startSettings)
function VRSettingsScreen.register(modDirectory, api)
    local controller = VRSettingsScreen.new()
    controller.api = api
    if api ~= nil and api.settingIds ~= nil and api.liveSettings ~= nil and api.applySetting ~= nil then
        local ids, live = api.settingIds(), api.liveSettings()
        if type(ids) == "table" and type(live) == "table" then
            controller.settingIds = ids
            controller.liveKeys = live
        end
    end
    if api ~= nil and api.settingsPath ~= nil then
        local path = api.settingsPath()
        if type(path) == "string" and path ~= "" then
            controller.settingsFile = path
        end
    end
    if api ~= nil and api.startSettings ~= nil then
        local start = api.startSettings()
        if type(start) == "table" then
            controller.startSettings = start
        end
    end
    -- loadGui deletes the controller and returns nil when the XML cannot be opened
    if g_gui:loadGui(modDirectory .. "gui/VRSettingsScreen.xml", VRSettingsScreen.GUI_NAME, controller) ~= nil then
        VRSettingsScreen.INSTANCE = controller
        log("settings screen ready (%s)", controller.settingsFile)
        return controller
    end
    log("settings screen could not be loaded")
    return nil
end

function VRSettingsScreen.show()
    if VRSettingsScreen.INSTANCE ~= nil then
        g_gui:showGui(VRSettingsScreen.GUI_NAME)
    end
end

function VRSettingsScreen.new(target, custom_mt)
    local self = ScreenElement.new(target, custom_mt or VRSettingsScreen_mt)
    self.values = {}       -- key -> number (bools 0/1, frameLock -1 = auto)
    self.savedValues = {}  -- the starting values (file, else bridge start value, else default)
    self.rawTexts = {}     -- key -> the starting value's text, written back for unchanged keys
    self.resetKeys = {}    -- key -> true: reset to defaults, written in the screen's format
    self.settingsFile = VRSettingsScreen.DEFAULT_FILE
    self.startSettings = {}  -- key -> value text the bridge started with
    self.extraEntries = {} -- settings in the file that this screen does not know: written back unchanged
    self.optionValues = {} -- key -> the values behind the option's texts
    self.fileExists = false
    self.readFailed = false
    self.api = nil
    self.settingIds = nil  -- key -> id for api.applySetting; nil: older bridge, everything needs a restart
    self.liveKeys = nil    -- key -> true: applied at once on Save
    return self
end

-- The key needs a restart of the game to apply (always, with an older bridge).
function VRSettingsScreen:needsRestart(key)
    return self.liveKeys == nil or self.liveKeys[key] ~= true
end

function VRSettingsScreen:onGuiSetupFinished()
    VRSettingsScreen:superClass().onGuiSetupFinished(self)
    self:applyTexts()
end

function VRSettingsScreen:applyTexts()
    if self.titleText ~= nil then
        self.titleText:setText(text("title"))
    end
    for _, sec in ipairs({"view", "menu", "hud", "rendering", "window", "controllers", "advanced"}) do
        local header = self["header_" .. sec]
        if header ~= nil then
            header:setText(text("header_" .. sec))
        end
    end
    for _, s in ipairs(VRSettingsScreen.SETTINGS) do
        local label, tip = self["label_" .. s.key], self["tip_" .. s.key]
        -- with a bridge that applies settings live, mark the ones that still need a restart
        local marked = self.liveKeys ~= nil and self:needsRestart(s.key)
        if label ~= nil then
            label:setText(text("label_" .. s.key) .. (marked and text("restartSuffix") or ""))
        end
        if tip ~= nil then
            tip:setText(text("tip_" .. s.key) .. (marked and (" " .. text("tipRestart")) or ""))
        end
    end
    if self.buttonSave ~= nil then
        self.buttonSave:setText(text("save"))
    end
    if self.buttonReset ~= nil then
        self.buttonReset:setText(text("reset"))
    end
    if self.buttonBack ~= nil then
        self.buttonBack:setText(text("back"))
    end
    if self.buttonResetHud ~= nil then
        self.buttonResetHud:setText(text("resetHud"))
        -- (an older bridge has no HUD layout)
        local api = self.api
        if self.buttonResetHud.setVisible ~= nil then
            self.buttonResetHud:setVisible(api ~= nil and api.resetHudLayout ~= nil)
        end
    end
    if self.buttonBox ~= nil then
        self.buttonBox:invalidateLayout()
    end
end

function VRSettingsScreen:onOpen()
    VRSettingsScreen:superClass().onOpen(self)
    self:readFile()
    self.resetKeys = {}
    for _, s in ipairs(VRSettingsScreen.SETTINGS) do
        self.values[s.key] = self.savedValues[s.key]
    end
    self:refreshOptions()
    if self.noteText ~= nil then
        self.noteText:setText(self:noteString() .. (self.fileExists and "" or (" " .. text("noteNew"))))
    end
    self:setStatus(self.readFailed and text("readFailed") or "")
    if self.boxLayout ~= nil then
        -- the row containers' background comes from Lua, as in the base game's settings pages
        -- (SettingsGeneralFrame:onFrameOpen); the profile alone draws them opaque white
        local isAlternate = true
        for _, container in pairs(self.boxLayout.elements) do
            if container.name == "sectionHeader" then
                isAlternate = true
            elseif container.profile == "fs25_multiTextOptionContainer" and container.setImageColor ~= nil then
                container:setImageColor(nil, unpack(VRSettingsScreen.COLOR_ALTERNATING[isAlternate]))
                isAlternate = not isAlternate
            end
        end
        self.boxLayout:invalidateLayout()
    end
end

function VRSettingsScreen:noteString()
    return text(self.liveKeys ~= nil and "noteLive" or "note")
end

-- After a save: applies every live key in the bridge, changed or not: the bridge may run another
-- value than the file (the projection key, Left Alt + J, or an earlier apply that failed); it only
-- acts on and logs real changes. Returns the status text, listing the keys still waiting for a
-- restart: restart-only keys whose saved value differs from the one the bridge started with (also
-- from an earlier save), and live keys the bridge did not take.
function VRSettingsScreen:applyChanges(changed)
    if self.settingIds == nil then
        return text("saved")
    end
    local restart = {}
    for _, s in ipairs(VRSettingsScreen.SETTINGS) do
        local v = self.values[s.key]
        local pending
        if not self:needsRestart(s.key) then
            pending = false
            local id = self.settingIds[s.key]
            local ok, applied = false, false
            if id ~= nil then
                ok, applied = pcall(self.api.applySetting, id, v)
            end
            pending = not ok or applied ~= true
            if not pending and s.key == "symmetricFrustum" and VRMod ~= nil and self.api.getSymmetric ~= nil then
                VRMod.symmetric = self.api.getSymmetric()  -- the projection key (Left Alt + J) toggles from here
            end
        else
            local start = parseValue(s, self.startSettings[s.key])
            if start ~= nil then
                pending = v ~= start
            else
                pending = changed[s.key] == true
            end
        end
        if pending then
            table.insert(restart, text("label_" .. s.key))
        end
    end
    if #restart == 0 then
        return text("savedLive")
    end
    return string.format(text("savedRestart"), table.concat(restart, ", "))
end

function VRSettingsScreen:setStatus(str)
    if self.statusText ~= nil then
        self.statusText:setText(str or "")
    end
end

-- Reads settings.xml into savedValues/rawTexts and extraEntries. Keys it lacks (or has no valid
-- value for) start from the bridge's start value, else the built-in default.
function VRSettingsScreen:readFile()
    self.extraEntries = {}
    self.fileExists = false
    self.readFailed = false
    self.savedValues = {}
    self.rawTexts = {}
    self:readEntries()
    for _, s in ipairs(VRSettingsScreen.SETTINGS) do
        if self.savedValues[s.key] == nil then
            local raw = self.startSettings[s.key]
            local v = parseValue(s, raw)
            if v ~= nil then
                self.savedValues[s.key] = v
                self.rawTexts[s.key] = trim(raw)
            else
                self.savedValues[s.key] = s.def
                self.rawTexts[s.key] = formatValue(s, s.def)
            end
        end
    end
end

function VRSettingsScreen:readEntries()
    local path = self.settingsFile
    if not fileExists(path) then
        return
    end
    self.fileExists = true
    local ok, err = pcall(function()
        local xml = loadXMLFile("fs25vrPlayerSettings", path)
        if xml == nil or xml == 0 then
            self.readFailed = true
            return
        end
        local lowerToKey = {}
        for _, s in ipairs(VRSettingsScreen.SETTINGS) do
            lowerToKey[string.lower(s.key)] = s.key
        end
        local extraIndex = {}
        local i = 0
        while true do
            local base = string.format("fs25vr.setting(%d)", i)
            if not hasXMLProperty(xml, base) then
                break
            end
            local name = getXMLString(xml, base .. "#key")
            local raw = getXMLString(xml, base .. "#value")
            if name ~= nil and name ~= "" then
                -- the bridge matches keys case-insensitively and applies entries in order: the last one wins
                local key = lowerToKey[string.lower(name)]
                if key ~= nil then
                    local v = parseValue(VRSettingsScreen.BY_KEY[key], raw)
                    if v ~= nil then
                        self.savedValues[key] = v
                        self.rawTexts[key] = raw
                    else
                        log("settings.xml: %s=\"%s\" is not a valid value (the bridge keeps its start value)", name, tostring(raw))
                    end
                elseif VRSettingsScreen.OLD_KEYS[string.lower(name)] then
                    -- an old key (OLD_KEYS): not kept, Save drops it
                else
                    local lower = string.lower(name)
                    if extraIndex[lower] == nil then
                        table.insert(self.extraEntries, {key = name, value = raw or ""})
                        extraIndex[lower] = #self.extraEntries
                    else
                        self.extraEntries[extraIndex[lower]].value = raw or ""
                    end
                end
            end
            i = i + 1
        end
        delete(xml)
    end)
    if not ok then
        self.readFailed = true
        log("could not read %s: %s", path, tostring(err))
    end
end

function VRSettingsScreen:writeFile()
    local ok, err = pcall(function()
        local dir = string.match(self.settingsFile, "^(.*)[/\\][^/\\]*$")
        local parent = dir ~= nil and string.match(dir, "^(.*)[/\\][^/\\]*$") or nil
        if parent ~= nil then
            createFolder(parent .. "/")  -- modSettings
        end
        if dir ~= nil then
            createFolder(dir .. "/")
        end
        local xml = createXMLFile("fs25vrPlayerSettings", self.settingsFile, "fs25vr")
        if xml == nil or xml == 0 then
            error("createXMLFile failed")
        end
        setXMLInt(xml, "fs25vr#version", 1)
        local i = 0
        local function add(key, value)
            local base = string.format("fs25vr.setting(%d)", i)
            setXMLString(xml, base .. "#key", key)
            setXMLString(xml, base .. "#value", value)
            i = i + 1
        end
        for _, s in ipairs(VRSettingsScreen.SETTINGS) do
            -- a key an older bridge does not know (it would ignore it, and later let it override fs25vr.ini):
            -- written only if the file already held it
            local unknown = VRSettingsScreen.NEWER_KEYS[s.key] and self.rawTexts[s.key] == nil
                and (self.settingIds == nil or self.settingIds[s.key] == nil)
            if not unknown then
                add(s.key, self:valueText(s))
            end
        end
        for _, e in ipairs(self.extraEntries) do
            add(e.key, e.value)
        end
        local saved = saveXMLFile(xml)
        delete(xml)
        if saved == false then
            error("saveXMLFile failed")
        end
    end)
    if not ok then
        log("could not save %s: %s", self.settingsFile, tostring(err))
    end
    return ok
end

-- The text written for a key: its original text while unchanged (and not reset), else the screen's.
function VRSettingsScreen:valueText(s)
    local v = self.values[s.key]
    if v == self.savedValues[s.key] and not self.resetKeys[s.key] and self.rawTexts[s.key] ~= nil then
        return self.rawTexts[s.key]
    end
    return formatValue(s, v)
end

-- The values an option offers: enum values, or the float presets plus the current value if off-grid.
function VRSettingsScreen:buildOption(s, current)
    local values, texts = {}, {}
    if s.kind == "bool" then
        values = {0, 1}
        texts = {text("off"), text("on")}
    elseif s.values ~= nil then
        for i, v in ipairs(s.values) do
            values[i] = v
            texts[i] = text(s.names[i])
        end
        -- offGrid (a number with presets): a value from the file between the presets is offered too
        if s.offGrid ~= nil and current ~= nil then
            local at = #values + 1
            for i, v in ipairs(values) do
                if v == current then
                    at = nil
                    break
                elseif at > #values and v > current then
                    at = i
                end
            end
            if at ~= nil then
                table.insert(values, at, current)
                table.insert(texts, at, tostring(current) .. s.offGrid)
            end
        end
    else
        local n = math.floor((s.to - s.from) / s.step + 0.5)
        local found = false
        for i = 0, n do
            local v = round(s.from + i * s.step, s.dec)
            if not found and current ~= nil and math.abs(current - v) < 1e-4 then
                found = true
                v = current
            elseif not found and current ~= nil and current < v then
                table.insert(values, current)
                found = true
            end
            table.insert(values, v)
        end
        if not found and current ~= nil then
            table.insert(values, current)
        end
        for i, v in ipairs(values) do
            -- off-grid values show their extra decimals
            local str = string.format("%." .. s.dec .. "f", v)
            if math.abs(tonumber(str) - v) > 1e-4 then
                str = formatValue(s, v)
            end
            texts[i] = str .. s.unit
        end
    end
    return values, texts
end

function VRSettingsScreen:refreshOptions()
    for _, s in ipairs(VRSettingsScreen.SETTINGS) do
        local element = self["opt_" .. s.key]
        if element ~= nil then
            local current = self.values[s.key]
            local values, texts = self:buildOption(s, current)
            self.optionValues[s.key] = values
            element:setTexts(texts)
            local state = 1
            for i, v in ipairs(values) do
                if v == current then
                    state = i
                    break
                end
            end
            element:setState(state)
        end
    end
end

function VRSettingsScreen:isDirty()
    for _, s in ipairs(VRSettingsScreen.SETTINGS) do
        if self.values[s.key] ~= self.savedValues[s.key] then
            return true
        end
    end
    return false
end

function VRSettingsScreen:onClickOption(state, element)
    local key = element ~= nil and element.id ~= nil and string.sub(element.id, 5) or nil
    local values = key ~= nil and self.optionValues[key] or nil
    if values ~= nil and values[state] ~= nil then
        self.values[key] = values[state]
        self:setStatus(self:isDirty() and text("unsaved") or "")
    end
end

function VRSettingsScreen:onClickSave()
    if self.readFailed then
        self:setStatus(text("readFailed"))
        return
    end
    if self:writeFile() then
        local changed = {}
        for _, s in ipairs(VRSettingsScreen.SETTINGS) do
            changed[s.key] = self.values[s.key] ~= self.savedValues[s.key]
            self.rawTexts[s.key] = self:valueText(s)
            self.savedValues[s.key] = self.values[s.key]
        end
        self.resetKeys = {}
        self.fileExists = true
        local status = self:applyChanges(changed)
        log("player settings saved to %s: %s", self.settingsFile, status)
        self:setStatus(status)
        if self.noteText ~= nil then
            self.noteText:setText(self:noteString())
        end
    else
        self:setStatus(text("saveFailed"))
    end
end

function VRSettingsScreen:onClickReset()
    for _, s in ipairs(VRSettingsScreen.SETTINGS) do
        self.values[s.key] = s.def
        self.resetKeys[s.key] = true
    end
    self:refreshOptions()
    self:setStatus(self:isDirty() and text("resetDone") or "")
end

-- The HUD panels' placements (hudLayout.xml, kept by the bridge; moved with the controllers): all
-- back to the flat HUD layout, at once (not part of Save)
function VRSettingsScreen:onClickResetHud()
    if self.api == nil or self.api.resetHudLayout == nil then
        return
    end
    YesNoDialog.show(self.onResetHudAnswer, self, text("resetHudText"), text("discardTitle"))
end

function VRSettingsScreen:onResetHudAnswer(yes)
    if not yes then
        return
    end
    local ok, done = pcall(self.api.resetHudLayout)
    self:setStatus(ok and done and text("resetHudDone") or text("resetHudFailed"))
end

function VRSettingsScreen:onClickBack()
    if self:isDirty() then
        YesNoDialog.show(self.onDiscardAnswer, self, text("discardText"), text("discardTitle"))
    else
        self:changeScreen(nil)
    end
    return false
end

function VRSettingsScreen:onDiscardAnswer(yes)
    if yes then
        self:changeScreen(nil)
    end
end
