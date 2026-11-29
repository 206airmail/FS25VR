--
-- FS25_VR - stereoscopic 6DOF VR for Farming Simulator 25
--
-- The native bridge (dinput8.dll) drives an OpenXR session and composites the game's frames
-- into the headset. This script places the game camera at the exact eye position and
-- orientation the bridge asks for, with that eye's asymmetric projection, every frame:
--
--   * In a cab the head is anchored to the seat (a node fixed to the vehicle), so leaning,
--     ducking and looking around move you inside the cab while the cab moves with the vehicle.
--   * On foot the head is anchored to the player's body: mouse/stick turns the body, the
--     headset adds full 6DOF on top (look, lean, crouch). Pitch comes only from the headset.
--   * Exterior / third person cameras keep their position and heading; the horizon stays level.
--
-- Menus, the map, shops and loading screens are shown on a flat screen in front of you.
--
-- The game's own camera transform is saved before VR offsets are applied and restored before
-- the game updates the camera again, so camera smoothing and game logic never feed on VR offsets.
--

VRMod = {}
VRMod.modDirectory = g_currentModDirectory
VRMod.modName = g_currentModName

-- One-shot actions (modDesc.xml, rebindable under Controls; by default Left Alt + a letter, which the
-- base game leaves free: the F keys open its debug views). Action name -> handler method.
VRMod.KEY_ACTIONS = {
    FS25VR_RECENTER = "onRecenterAction",
    FS25VR_TOGGLE = "onToggleAction",
    FS25VR_HUD = "onHudAction",
    FS25VR_SSAO = "onSsaoAction",
    FS25VR_PROJECTION = "onProjectionAction",
    FS25VR_SETTINGS = "onSettingsAction",
}
-- With both eyes in one frame the bridge shows the HUD on its own panel in front of you (hudLayer
-- in fs25vr.ini; api.hudLayer()). Otherwise the HUD is drawn flat into each eye's image, at the
-- edges of your vision: then it is hidden while the 3D view is in VR. The HUD key (Left Alt + H) overrides either default.
VRMod.hideHud = nil  -- nil: the default above; true/false: the player's choice (HUD key)
VRMod.symmetric = true

-- Ambient occlusion: quality 1 ("Low") is SAO, a purely spatial pass; quality 2 and up is XeGTAO.
-- With the bridge's centred per-eye projection both are consistent between the eyes (the AO
-- shaders assume a centred frustum), so the player's setting is kept. The SSAO key (Left Alt + O) can force SAO.
VRMod.SSAO_SAO = 1
VRMod.forceSAO = false

-- Head position offset, moved while held: one per vehicle (in the cab) and one on foot, saved in
-- modSettings/FS25_VR.xml. Axis 1 = right, 2 = up, 3 = back (camera space). These are input
-- actions (modDesc.xml), rebindable in the game's controls menu; by default Right Alt + numpad,
-- because the plain numpad keys drive lights and indicators in the base game.
VRMod.OFFSET_ACTIONS = {
    FS25VR_HEAD_LEFT = {1, -1},
    FS25VR_HEAD_RIGHT = {1, 1},
    FS25VR_HEAD_UP = {2, 1},
    FS25VR_HEAD_DOWN = {2, -1},
    FS25VR_HEAD_FORWARD = {3, -1},
    FS25VR_HEAD_BACK = {3, 1},
}
VRMod.ACTION_OFFSET_RESET = "FS25VR_HEAD_RESET"
VRMod.OFFSET_SPEED = 0.15  -- metres per second
VRMod.OFFSET_LIMIT = 1.0   -- metres per axis

local function log(fmt, ...)
    print(string.format("[FS25_VR] " .. fmt, ...))
end

function VRMod:loadMap(name)
    self.enabled = true
    self.cams = {}
    self.messageText = nil
    self.messageTime = 0
    self.lastFrame = -1
    self.wasRunning = false
    self.offsetHeld = {}
    self.offsetDirty = false
    self.activeOffsetKey = nil

    if g_dedicatedServer ~= nil then
        -- dedicated server: no camera, no GUI, nothing to render; the mod stays inert
        self.api = nil
        return
    end

    local ok, api = pcall(setStereoRendering, true)
    if ok and type(api) == "table" and api.getView ~= nil then
        self.api = api
        log("native bridge v%d connected (%s)", api.version or 0, api.status and api.status() or "?")
        -- The projection key (Left Alt + J) toggles the bridge's projection mode, which starts from symmetricFrustum in its ini
        if api.getSymmetric ~= nil then
            VRMod.symmetric = api.getSymmetric()
        end
    else
        self.api = nil
        log("native bridge not found - install dinput8.dll and openxr_loader.dll into the game's x64 folder")
        return
    end

    self:installHooks()
    self:loadOffsets()
    -- settings screen (VRSettingsScreen.lua), opened by the settings key (Left Alt + S)
    if VRSettingsScreen ~= nil and VRSettingsScreen.INSTANCE == nil then
        local guiOk, guiErr = pcall(VRSettingsScreen.register, self.modDirectory, self.api)
        if not guiOk then
            log("could not load the settings screen: %s", tostring(guiErr))
        end
    end
    -- the player may have registered its actions before this mod's hook was in place
    if g_localPlayer ~= nil and g_localPlayer.inputComponent ~= nil and PlayerInputComponent.INPUT_CONTEXT_NAME ~= nil then
        -- outside the game's own registration: open and close the player context explicitly
        g_inputBinding:beginActionEventsModification(PlayerInputComponent.INPUT_CONTEXT_NAME)
        self:registerOffsetActions(g_localPlayer.inputComponent, PlayerInputComponent.INPUT_CONTEXT_NAME)
        g_inputBinding:endActionEventsModification()
    end

    -- Helper nodes stay linked to the root node: anything linked under a vehicle's node is deleted
    -- with the vehicle. The eye pose is composed in Lua (applyEye) instead of linking under the anchor.
    self.worldAnchor = createTransformGroup("vrWorldAnchor")
    link(getRootNode(), self.worldAnchor)

    -- latency calibration marker (see VRMod:draw)
    self.markerOverlay = createImageOverlay(self.modDirectory .. "marker.dds")
end

function VRMod:updateSSAO()
    if not VRMod.forceSAO then
        self:restoreSSAO()
        return
    end
    local quality = getSSAOQuality()
    if quality ~= nil and quality > VRMod.SSAO_SAO then
        self.savedSSAOQuality = quality  -- the player's setting (re-read in case it was changed)
        setSSAOQuality(VRMod.SSAO_SAO)
    end
end

function VRMod:restoreSSAO()
    if self.savedSSAOQuality ~= nil then
        setSSAOQuality(self.savedSSAOQuality)
        self.savedSSAOQuality = nil
    end
end

function VRMod:hudOnLayer()
    return self.api ~= nil and self.api.hudLayer ~= nil and self.api.hudLayer()
end

function VRMod:hudHiddenInVr()
    if VRMod.hideHud ~= nil then
        return VRMod.hideHud
    end
    return not self:hudOnLayer()
end

function VRMod:updateHud(inVr)
    local hud = g_currentMission ~= nil and g_currentMission.hud or nil
    if hud == nil or hud.setIsVisible == nil then
        return
    end
    if inVr and self:hudHiddenInVr() then
        local visible = hud.getIsVisible == nil or hud:getIsVisible()
        -- also when the game showed the HUD again behind our back (the flag alone would latch)
        if visible then
            hud:setIsVisible(false)
            self.hudHidden = true
        end
    elseif self.hudHidden then
        hud:setIsVisible(true)
        self.hudHidden = false
    end
end

---------------------------------------------------------------------------------------------------
-- HUD split (#22): with the HUD on its own layer the bridge shows the input help, the map, the
-- vehicle box and the clock strip each on its own panel, the rest of the HUD on the centre panel.
-- While the HUD draws, each element's rectangle goes to the bridge (vr.setHudRect, screen
-- coordinates); an element not reported in a frame has no panel (it shows on the centre panel).
-- Placement per panel (degrees right / up from its flat-HUD spot): hud*Yaw / hud*Pitch in the
-- settings, live through VRMod:setHudPlacement (for dragging, #14).

VRMod.HUD_PANEL = {help = 0, map = 1, vehicle = 2, info = 3, centre = 4}

function VRMod:getHudPlacement(name)
    local id = VRMod.HUD_PANEL[name]
    if id == nil or self.api == nil or self.api.hudPlacement == nil then
        return nil
    end
    return self.api.hudPlacement(id)
end

-- live, not saved (the settings screen writes settings.xml)
function VRMod:setHudPlacement(name, yaw, pitch)
    local id = VRMod.HUD_PANEL[name]
    if id == nil or self.api == nil or self.api.setHudPlacement == nil then
        return false
    end
    return self.api.setHudPlacement(id, yaw, pitch)
end

function VRMod:reportHudRect(name, x0, y0, x1, y1)
    if not VRMod.hudRectsActive or x1 <= x0 or y1 <= y0 then
        return
    end
    -- a few pixels of margin (outlines, glyph edges)
    local px, py = 4 * (g_pixelSizeX or 1 / 1920), 4 * (g_pixelSizeY or 1 / 1080)
    self.api.setHudRect(VRMod.HUD_PANEL[name], x0 - px, y0 - py, x1 - x0 + 2 * px, y1 - y0 + 2 * py)
end

local function appendDraw(obj, after)
    if obj == nil or type(obj.draw) ~= "function" then
        return
    end
    local draw = obj.draw
    obj.draw = function(o, ...)
        draw(o, ...)
        if VRMod.hudRectsActive then
            after(o)
        end
    end
end

local function numbers(...)
    for i = 1, select("#", ...) do
        if type(select(i, ...)) ~= "number" then
            return false
        end
    end
    return true
end

-- The input help grows down from its anchor by a varying number of lines: its bottom is the lowest
-- line top its draw functions return (the help lines, extra texts, the vehicle schema, extensions).
function VRMod:hookInputHelp(help)
    local function lowest(y)
        if type(y) == "number" and VRMod.helpMinY ~= nil and y < VRMod.helpMinY then
            VRMod.helpMinY = y
        end
    end
    for _, name in ipairs({"drawInputHelpElement", "drawExtraText", "drawVehicleSchema"}) do
        local fn = help[name]
        if type(fn) == "function" then
            help[name] = function(o, ...)
                local y, y2 = fn(o, ...)
                lowest(y)
                return y, y2
            end
        end
    end
    -- the combo block (gamepad / mouse combos) is rendered by draw itself
    local combo = help.comboBg
    if combo ~= nil and type(combo.renderCustom) == "function" then
        local renderCustom = combo.renderCustom
        combo.renderCustom = function(ov, x, y, ...)
            lowest(y)
            return renderCustom(ov, x, y, ...)
        end
    end
    local function wrapExtensions(list)
        for _, ext in pairs(list or {}) do
            if type(ext) == "table" and not ext.vrRectWrapped and type(ext.draw) == "function" then
                ext.vrRectWrapped = true
                local draw = ext.draw
                ext.draw = function(e, ...)
                    local y = draw(e, ...)
                    lowest(y)
                    return y
                end
            end
        end
    end
    local draw = help.draw
    help.draw = function(o, offsetX, offsetY, ...)
        if not VRMod.hudRectsActive or o.lineBg == nil then
            return draw(o, offsetX, offsetY, ...)
        end
        wrapExtensions(o.helpExtensions)
        wrapExtensions(o.infoExtensions)
        local x, top = o:getPosition()
        x, top = x + (offsetX or 0), top + (offsetY or 0)
        VRMod.helpMinY = top
        draw(o, offsetX, offsetY, ...)
        local bottom = VRMod.helpMinY
        VRMod.helpMinY = nil
        if bottom < top then
            VRMod:reportHudRect("help", x, bottom, x + o.lineBg.width, top)
        end
    end
end

-- Once per HUD instance (a new one each mission).
function VRMod:hookHudRects()
    local hud = g_currentMission ~= nil and g_currentMission.hud or nil
    if hud == nil or hud.vrRectsHooked or self.api.setHudRect == nil then
        return
    end
    hud.vrRectsHooked = true
    if hud.inputHelp ~= nil and type(hud.inputHelp.draw) == "function" then
        self:hookInputHelp(hud.inputHelp)
    end
    -- the speedometer box: its background parts, laid out by its draw
    appendDraw(hud.speedMeter, function(o)
        local bg, right = o.speedBg, o.speedBgRight
        if o.vehicle ~= nil and o.isVehicleDrawSafe and bg ~= nil and right ~= nil and
            numbers(bg.x, bg.y, bg.height, right.x, right.width) then
            VRMod:reportHudRect("vehicle", bg.x, bg.y, right.x + right.width, bg.y + bg.height)
        end
    end)
    -- weather, date, clock and money: one strip of backgrounds
    appendDraw(hud.gameInfoDisplay, function(o)
        local left, right = o.infoBgLeft, o.moneyBgRight
        if left ~= nil and right ~= nil and numbers(left.x, right.x, right.y, right.width, right.height) then
            VRMod:reportHudRect("info", left.x, right.y, right.x + right.width, right.y + right.height)
        end
    end)
    -- the minimap (its background, or the map itself), with the map-size glyph; the large map
    -- layouts stay on the centre panel
    appendDraw(hud.ingameMap, function(o)
        local l = o.layout
        if not o.isVisible or l == nil then
            return
        end
        local x, y, w, h
        local bg = l.background
        if bg ~= nil and numbers(bg.x, bg.y, bg.width, bg.height) and bg.width > 0 then
            x, y, w, h = bg.x, bg.y, bg.width, bg.height
        elseif l.getPosition ~= nil and l.getWidth ~= nil and l.getHeight ~= nil then
            x, y = l:getPosition()
            w, h = l:getWidth(), l:getHeight()
        end
        local mini = IngameMapState == nil or o.state == IngameMapState.MINIMAP_ROUND or o.state == IngameMapState.MINIMAP_SQUARE
        if not mini or not numbers(x, y, w, h) or w <= 0 or h <= 0 or w > 0.45 or h > 0.6 then
            return
        end
        local x1, y1 = x + w, y + h
        -- the unread-messages badge (above the square map's background)
        local badge = l.unreadMessagesBg
        if badge ~= nil and numbers(badge.x, badge.y, badge.width, badge.height) and badge.width > 0 and badge.width < 0.2 then
            x, y = math.min(x, badge.x), math.min(y, badge.y)
            x1, y1 = math.max(x1, badge.x + badge.width), math.max(y1, badge.y + badge.height)
        end
        local glyph = o.toggleMapSizeGlyph
        if glyph ~= nil and l.getShowsToggleAction ~= nil and l:getShowsToggleAction() and glyph.getPosition ~= nil and
            glyph.getWidth ~= nil and glyph.getHeight ~= nil then
            local gx, gy = glyph:getPosition()
            local gw, gh = glyph:getWidth(), glyph:getHeight()
            if numbers(gx, gy, gw, gh) and gw > 0 and gh > 0 and gw < 0.2 and gh < 0.2 then
                x, y = math.min(x, gx), math.min(y, gy)
                x1, y1 = math.max(x1, gx + gw), math.max(y1, gy + gh)
            end
        end
        VRMod:reportHudRect("map", x, y, x1, y1)
    end)
    log("HUD split: element rectangles hooked")
end

function VRMod:restoreFrameLimiter()
    if not self.limiterOverridden then
        return
    end
    self.limiterOverridden = false
    local ok, limit = pcall(function()
        return g_gameSettings:getValue(GameSettings.SETTING.FRAME_LIMIT or "frameLimit")
    end)
    limit = ok and tonumber(limit) or 60
    setFramerateLimiter(limit > 0, limit)
end

function VRMod:deleteMap()
    if self.api == nil then
        return
    end
    self:restoreFrameLimiter()
    self:restoreSSAO()
    self:updateHud(false)
    if self.offsetDirty then
        self:saveOffsets()
    end
    for cam, _ in pairs(self.cams) do
        self:restoreCamera(cam, true)
    end
    self.cams = {}
    if self.worldAnchor ~= nil and entityExists(self.worldAnchor) then
        delete(self.worldAnchor)
    end
    self.worldAnchor = nil
    if self.markerOverlay ~= nil and self.markerOverlay ~= 0 then
        delete(self.markerOverlay)
        self.markerOverlay = nil
    end
end

function VRMod:installHooks()
    if VRMod.hooksInstalled then
        return
    end
    VRMod.hooksInstalled = true

    VehicleCamera.update = Utils.prependedFunction(VehicleCamera.update, function(cam, dt)
        VRMod:restoreCamera(cam.cameraNode, false)
    end)
    VehicleCamera.update = Utils.appendedFunction(VehicleCamera.update, function(cam, dt)
        VRMod:onVehicleCameraUpdated(cam)
    end)
    VehicleCamera.onDeactivate = Utils.prependedFunction(VehicleCamera.onDeactivate, function(cam)
        VRMod:restoreCamera(cam.cameraNode, true)
    end)

    -- PlayerCamera:update is not part of the published sources; fall back to updatePosition,
    -- which runs last in the camera update.
    local playerUpdate = PlayerCamera.update ~= nil and "update" or "updatePosition"
    PlayerCamera[playerUpdate] = Utils.prependedFunction(PlayerCamera[playerUpdate], function(pc, dt)
        local cam = getCamera()
        if VRMod.cams[cam] ~= nil then
            VRMod:restoreCamera(cam, false)
        end
    end)
    PlayerCamera[playerUpdate] = Utils.appendedFunction(PlayerCamera[playerUpdate], function(pc, dt)
        VRMod:onPlayerCameraUpdated(pc)
    end)
    -- The game registers its always-available actions (menu, map, pause...) here, both on foot and
    -- in a vehicle's input context; the head offset actions are added alongside them.
    PlayerInputComponent.registerGlobalPlayerActionEvents = Utils.appendedFunction(
        PlayerInputComponent.registerGlobalPlayerActionEvents, function(component, context)
            VRMod:registerOffsetActions(component, context)
        end)
    -- Hand tool crosshairs are drawn at the screen centre. Each eye's frustum is off-centre, so
    -- move them to where that eye's straight-ahead direction lands; both eyes then agree.
    -- (createCrosshairOverlayFromFile builds its own overlay, e.g. the spray can's, so it needs the hook too)
    for _, fn in ipairs({"createCrosshairOverlay", "createCrosshairOverlayFromFile"}) do
        if HandTool ~= nil and HandTool[fn] ~= nil then
            HandTool[fn] = Utils.overwrittenFunction(HandTool[fn], function(tool, superFunc, ...)
                return VRMod:wrapCrosshair(superFunc(tool, ...))
            end)
        end
    end
    log("camera hooks installed (PlayerCamera.%s)", playerUpdate)
end

function VRMod:wrapCrosshair(overlay)
    if type(overlay) ~= "table" or overlay.vrWrapped or overlay.render == nil then
        return overlay
    end
    overlay.vrWrapped = true
    local render = overlay.render
    overlay.render = function(o, ...)
        local dx, dy = VRMod.crosshairDX or 0, VRMod.crosshairDY or 0
        if (dx ~= 0 or dy ~= 0) and o.getPosition ~= nil and o.setPosition ~= nil then
            local x, y = o:getPosition()
            o:setPosition(x + dx, y + dy)
            render(o, ...)
            o:setPosition(x, y)
        else
            render(o, ...)
        end
    end
    return overlay
end

-- True when the 3D view should be rendered stereoscopically this frame.
function VRMod:isStereoAllowed()
    if not self.enabled or self.api == nil or self.worldAnchor == nil then
        return false
    end
    if g_gui ~= nil and g_gui:getIsGuiVisible() and not self:isConversationOnly() then
        return false
    end
    return true
end

-- True when the only GUI open is the NPC conversation dialog (no menu screen, no other dialog). The
-- world camera stays the player camera then, so the view stays stereo; the dialog is drawn in the UI layer.
function VRMod:isConversationOnly()
    local gui = g_gui
    if gui == nil or gui.currentGui ~= nil or ConversationDialog == nil or ConversationDialog.INSTANCE == nil then
        return false
    end
    local dialogs = gui.dialogs
    return dialogs ~= nil and #dialogs == 1 and dialogs[1].target == ConversationDialog.INSTANCE
end

---------------------------------------------------------------------------------------------------
-- camera state

local function nearlyEqual(a, b)
    return math.abs(a - b) < 0.00001
end

function VRMod:getCamState(cam)
    local s = self.cams[cam]
    if s == nil then
        s = {applied = false}
        s.fov = getFovY(cam)
        s.offX, s.offY = getProjectionOffset(cam)
        s.tx, s.ty, s.tz = getTranslation(cam)
        s.rx, s.ry, s.rz = getRotation(cam)
        self.cams[cam] = s
    end
    return s
end

-- Puts back the game's own transform and projection, unless the game has since overwritten them.
function VRMod:restoreCamera(cam, includeProjection)
    local s = self.cams[cam]
    if s == nil or not entityExists(cam) then
        return
    end
    if s.applied then
        local x, y, z = getTranslation(cam)
        local rx, ry, rz = getRotation(cam)
        if nearlyEqual(x, s.vx) and nearlyEqual(y, s.vy) and nearlyEqual(z, s.vz)
            and nearlyEqual(rx, s.vrx) and nearlyEqual(ry, s.vry) and nearlyEqual(rz, s.vrz) then
            setTranslation(cam, s.tx, s.ty, s.tz)
            setRotation(cam, s.rx, s.ry, s.rz)
        end
        s.applied = false
    end
    if includeProjection and s.projApplied then
        if nearlyEqual(getFovY(cam), s.vfov) then
            setFovY(cam, s.fov)
        end
        setProjectionOffset(cam, s.offX, s.offY)
        s.projApplied = false
    end
end

-- Places 'cam' at the current VR eye, relative to 'anchor' (a node oriented like a camera:
-- -Z forward, +Y up, origin at the neutral head position). Returns true if applied.
function VRMod:applyEye(cam, anchorFn)
    if cam == nil or cam == 0 then
        return false
    end
    self:updatePlaneBlocker()  -- before getView, which hands out head or eye views accordingly
    local ok, eye, px, py, pz, qx, qy, qz, qw, fovY, offX, offY, frame, second = self.api.getView()
    if not ok then
        return false
    end
    -- liveYaw: the heading the anchor would have now if it were not held for the second eye
    -- turnContext: 1 = on foot (first person), 2 = vehicle cab, 3 = other camera (see setTurn)
    local anchor, offsetKey, liveYaw, turnContext = anchorFn(eye, frame, second)
    if anchor == nil then
        return false
    end
    -- the offset only changes on the first frame of a pair, so both images of a pair agree
    self.activeOffsetKey = offsetKey
    if not second or offsetKey ~= self.pairOffsetKey or self.pairOx == nil then
        self.pairOffsetKey = offsetKey
        local o = offsetKey ~= nil and self.offsets[offsetKey] or nil
        if o ~= nil then
            self.pairOx, self.pairOy, self.pairOz = o[1], o[2], o[3]
        else
            self.pairOx, self.pairOy, self.pairOz = 0, 0, 0
        end
    end
    px, py, pz = px + self.pairOx, py + self.pairOy, pz + self.pairOz

    local s = self:getCamState(cam)
    if not s.applied then
        -- remember the game's values for this frame
        s.tx, s.ty, s.tz = getTranslation(cam)
        s.rx, s.ry, s.rz = getRotation(cam)
    end
    local fov = getFovY(cam)
    if not s.projApplied or not nearlyEqual(fov, s.vfov) then
        s.fov = fov  -- the game's own field of view
    end

    -- eye pose in the world = anchor's world transform * (head position, head rotation)
    local wx, wy, wz = localToWorld(anchor, px, py, pz)
    local ax, ay, az, aw = getWorldQuaternion(anchor)
    local wqx = aw * qx + ax * qw + ay * qz - az * qy
    local wqy = aw * qy - ax * qz + ay * qw + az * qx
    local wqz = aw * qz + ax * qy - ay * qx + az * qw
    local wqw = aw * qw - ax * qx - ay * qy - az * qz
    setWorldTranslation(cam, wx, wy, wz)
    setWorldQuaternion(cam, wqx, wqy, wqz, wqw)
    setFovY(cam, fovY)
    setProjectionOffset(cam, offX, offY)

    s.vx, s.vy, s.vz = getTranslation(cam)
    s.vrx, s.vry, s.vrz = getRotation(cam)
    s.vfov = fovY
    s.applied = true
    s.projApplied = true
    -- two-plane mode (bridge 0.1.12+): only a frame whose camera is placed renders both eyes
    if self.api.commitView ~= nil then
        self.api.commitView(frame)
    end
    self.lastFrame = frame
    self.markerFrame = frame
    -- The headset turns each image by the heading change since it was rendered, so turns by
    -- mouse, stick or vehicle look smooth at the headset's refresh rate (bridge 0.1.11+).
    if self.api.setTurn ~= nil then
        local renderYaw = VRMod.headingOfNode(anchor)
        if renderYaw ~= nil then
            self.api.setTurn(renderYaw, liveYaw or renderYaw, cam, turnContext or 3)
        end
    end
    -- this eye's forward direction lands at (0.5 - offX, 0.5 - offY) on screen
    VRMod.crosshairDX, VRMod.crosshairDY = -offX, -offY
    if not self.didInitialRecenter then
        -- the bridge's start-up recentre may have happened with the headset off; do it again now
        self.didInitialRecenter = true
        self.api.recenter()
    end
    return true
end

-- World anchors (on foot, exterior cameras) only move on the first frame of a stereo pair, so
-- both images of a pair see the world from the same body position and heading. Otherwise turning
-- with the mouse or stick rotates the world between the left and right image, which the
-- compositor cannot correct (it only knows about head motion) and shows as tearing/doubling.
function VRMod:holdWorldAnchor(cam, eye, frame, second)
    if second == nil then
        second = eye == 1  -- bridge before 0.1.9
    end
    local hold = second and self.anchorCam == cam and self.anchorFrame == frame - 1
    if not hold then
        self.anchorCam = cam
        self.anchorFrame = frame
    end
    return hold
end

-- Level, heading-only anchor at a world position.
function VRMod:setWorldAnchor(x, y, z, dirX, dirZ)
    if math.abs(dirX) + math.abs(dirZ) > 0.0001 then
        self.worldAnchorYaw = math.atan2(-dirX, -dirZ)
    end
    setWorldTranslation(self.worldAnchor, x, y, z)
    setWorldRotation(self.worldAnchor, 0, self.worldAnchorYaw or 0, 0)
    return self.worldAnchor
end

-- Heading (radians about the world's up axis) of a direction in the world, in the convention of
-- setWorldAnchor and the bridge: atan2(-x, -z) of the forward (-Z) direction.
function VRMod.headingOf(dx, dz)
    if math.abs(dx) + math.abs(dz) < 0.0001 then
        return nil
    end
    return math.atan2(-dx, -dz)
end

function VRMod.headingOfNode(node)
    local dx, _, dz = localDirectionToWorld(node, 0, 0, -1)
    return VRMod.headingOf(dx, dz)
end

-- The game camera's heading direction (dx, dz): its forward direction, or its up vector when it
-- looks straight up or down.
function VRMod:getCameraHeadingDir(cam)
    local dx, _, dz = localDirectionToWorld(cam, 0, 0, -1)
    if math.abs(dx) + math.abs(dz) < 0.05 then
        local ux, _, uz = localDirectionToWorld(cam, 0, 1, 0)
        local _, fy, _ = localDirectionToWorld(cam, 0, 0, -1)
        if fy < 0 then
            dx, dz = ux, uz
        else
            dx, dz = -ux, -uz
        end
    end
    return dx, dz
end

-- Anchor at the game camera's position with its heading only.
function VRMod:getLevelAnchorForCamera(cam)
    local x, y, z = getWorldTranslation(cam)
    local dx, dz = self:getCameraHeadingDir(cam)
    return self:setWorldAnchor(x, y, z, dx, dz)
end

---------------------------------------------------------------------------------------------------
-- vehicles

-- Seat-fixed head node for an interior camera. The engine's own head-tracking node is used when
-- the camera was created with head tracking active; otherwise an equivalent one is built.
function VRMod:getSeatAnchor(vcam)
    if vcam.headTrackingNode ~= nil then
        return vcam.headTrackingNode
    end
    if vcam.vrSeatNode == nil then
        local posNode = vcam.cameraPositionNode
        local parent = getParent(posNode)
        if parent == 0 then
            return nil
        end
        local node = createTransformGroup("vrSeatNode")
        link(parent, node)
        -- Built lazily, so the camera's live pose may already include look rotation or zoom
        -- translation; use the pose the game recorded at load for a stable seat.
        if vcam.origTransX ~= nil then
            setTranslation(node, vcam.origTransX, vcam.origTransY, vcam.origTransZ)
        else
            setTranslation(node, localToLocal(posNode, parent, 0, 0, 0))
        end
        if vcam.rotateNode == posNode and vcam.origRotX ~= nil then
            setRotation(node, vcam.origRotX, vcam.origRotY, vcam.origRotZ)
        else
            setRotation(node, getRotation(posNode))
        end
        local dx, _, dz = localDirectionToLocal(node, parent, 0, 0, 1)
        if math.abs(dx) + math.abs(dz) > 0.0001 then
            setDirection(node, dx, 0, dz, 0, 1, 0)
        else
            setRotation(node, 0, 0, 0)
        end
        vcam.vrSeatNode = node
    end
    return vcam.vrSeatNode
end

function VRMod:onVehicleCameraUpdated(vcam)
    if not self:isStereoAllowed() then
        return
    end
    local cam = vcam.cameraNode
    if cam ~= getCamera() then
        return
    end
    self:applyEye(cam, function(eye, frame, second)
        if vcam.isInside then
            local file = vcam.vehicle ~= nil and vcam.vehicle.configFileName or "unknown"
            return self:getSeatAnchor(vcam), "cab:" .. file, nil, 2
        end
        if self:holdWorldAnchor(cam, eye, frame, second) then
            return self.worldAnchor, nil, VRMod.headingOf(self:getCameraHeadingDir(cam))
        end
        return self:getLevelAnchorForCamera(cam)
    end)
end

---------------------------------------------------------------------------------------------------
-- on foot

function VRMod:onPlayerCameraUpdated(pc)
    if not self:isStereoAllowed() then
        return
    end
    local cam = getCamera()
    if cam ~= pc.firstPersonCamera and cam ~= pc.thirdPersonCamera and cam ~= pc.thirdPersonConversationCamera then
        return
    end
    self:applyEye(cam, function(eye, frame, second)
        local offsetKey = cam == pc.firstPersonCamera and "foot" or nil
        local body = cam == pc.firstPersonCamera and pc.pitchNode ~= nil and pc.yawNode ~= nil
        if self:holdWorldAnchor(cam, eye, frame, second) then
            local liveYaw
            if body then
                local dx, _, dz = localDirectionToWorld(pc.yawNode, 0, 0, 1)
                liveYaw = VRMod.headingOf(dx, dz)
            else
                liveYaw = VRMod.headingOf(self:getCameraHeadingDir(cam))
            end
            return self.worldAnchor, offsetKey, liveYaw, body and 1 or 3
        end
        if body then
            -- body anchor: head position without view bobbing, heading from the body yaw
            local x, y, z = getWorldTranslation(pc.pitchNode)
            local dx, _, dz = localDirectionToWorld(pc.yawNode, 0, 0, 1)
            return self:setWorldAnchor(x, y, z, dx, dz), offsetKey, nil, 1
        end
        return self:getLevelAnchorForCamera(cam), offsetKey, nil, 3
    end)
end

---------------------------------------------------------------------------------------------------
-- head position offset

local function offsetFile()
    return getUserProfileAppPath() .. "modSettings/FS25_VR.xml"
end

function VRMod:loadOffsets()
    self.offsets = {}
    local ok, err = pcall(function()
        local path = offsetFile()
        if not fileExists(path) then
            return
        end
        local xml = loadXMLFile("fs25vrSettings", path)
        if xml == nil or xml == 0 then
            return
        end
        local i = 0
        while true do
            local key = string.format("fs25vr.offset(%d)", i)
            local name = getXMLString(xml, key .. "#name")
            if name == nil then
                break
            end
            self.offsets[name] = {getXMLFloat(xml, key .. "#x") or 0, getXMLFloat(xml, key .. "#y") or 0,
                getXMLFloat(xml, key .. "#z") or 0}
            i = i + 1
        end
        delete(xml)
    end)
    if not ok then
        log("could not read head offsets: %s", tostring(err))
    end
end

function VRMod:saveOffsets()
    self.offsetDirty = false
    local ok, err = pcall(function()
        createFolder(getUserProfileAppPath() .. "modSettings/")
        local xml = createXMLFile("fs25vrSettings", offsetFile(), "fs25vr")
        if xml == nil or xml == 0 then
            return
        end
        local names = {}
        for name, o in pairs(self.offsets) do
            if o[1] ~= 0 or o[2] ~= 0 or o[3] ~= 0 then
                table.insert(names, name)
            end
        end
        table.sort(names)
        for i, name in ipairs(names) do
            local o = self.offsets[name]
            local key = string.format("fs25vr.offset(%d)", i - 1)
            setXMLString(xml, key .. "#name", name)
            setXMLFloat(xml, key .. "#x", o[1])
            setXMLFloat(xml, key .. "#y", o[2])
            setXMLFloat(xml, key .. "#z", o[3])
        end
        saveXMLFile(xml)
        delete(xml)
    end)
    if not ok then
        log("could not save head offsets: %s", tostring(err))
    end
end

function VRMod:showOffset(name, quiet)
    local o = self.offsets[name] or {0, 0, 0}
    local where = name == "foot" and "on foot" or "this cab"
    self:showMessage(string.format("Head offset (%s): right %+.2f  up %+.2f  forward %+.2f m",
        where, o[1], o[2], -o[3]), quiet)
end

function VRMod:registerOffsetActions(component, context)
    if component.player == nil or not component.player.isOwner then
        return
    end
    local inputBinding = g_inputBinding
    context = context or inputBinding:getContextName()
    local oldContext = inputBinding:getContextName()
    if oldContext ~= context then
        inputBinding:beginActionEventsModification(context)
    end
    for name, _ in pairs(VRMod.OFFSET_ACTIONS) do
        if InputAction[name] ~= nil then
            -- called every frame while held (down + always); there is no release event to miss
            local _, eventId = inputBinding:registerActionEvent(InputAction[name], self, self.onOffsetAction,
                false, true, true, true)
            inputBinding:setActionEventTextVisibility(eventId, false)
        end
    end
    if InputAction[VRMod.ACTION_OFFSET_RESET] ~= nil then
        local _, eventId = inputBinding:registerActionEvent(InputAction[VRMod.ACTION_OFFSET_RESET], self,
            self.onOffsetResetAction, false, true, false, true)
        inputBinding:setActionEventTextVisibility(eventId, false)
    end
    for name, method in pairs(VRMod.KEY_ACTIONS) do
        if InputAction[name] ~= nil then
            local _, eventId = inputBinding:registerActionEvent(InputAction[name], self, self[method], false, true, false, true)
            inputBinding:setActionEventTextVisibility(eventId, false)
        end
    end
    if oldContext ~= context then
        inputBinding:beginActionEventsModification(oldContext)
    end
end

-- Called every frame while the key is held (the game dispatches input before the mission update);
-- the offset moves in update. A key counts as released in the first frame without this call (key
-- up, a menu, pause, a context change), so none can stay stuck down.
function VRMod:onOffsetAction(actionName, inputValue)
    if self.api ~= nil and VRMod.OFFSET_ACTIONS[actionName] ~= nil and (inputValue or 0) > 0 then
        self.offsetHeld[actionName] = g_updateLoopIndex
    end
end

function VRMod:onOffsetResetAction()
    local name = self.activeOffsetKey
    if self.api ~= nil and name ~= nil and self:isStereoAllowed() then
        self.offsets[name] = nil
        self:saveOffsets()
        self:showOffset(name)
    end
end

function VRMod:updateOffset(dt)
    for action, frame in pairs(self.offsetHeld) do
        if frame ~= g_updateLoopIndex then
            self.offsetHeld[action] = nil
        end
    end
    if next(self.offsetHeld) == nil then
        if self.offsetDirty then
            self:saveOffsets()
            if self.activeOffsetKey ~= nil then
                self:showOffset(self.activeOffsetKey)
            end
        end
        return
    end
    local name = self.activeOffsetKey
    if name == nil or not self:isStereoAllowed() then
        -- a menu opened (or an exterior camera): drop the keys
        self.offsetHeld = {}
        if self.offsetDirty then
            self:saveOffsets()
        end
        if name == nil then
            self:showMessage("Head offset: only in a cab or on foot", true)
        end
        return
    end
    local o = self.offsets[name]
    if o == nil then
        o = {0, 0, 0}
        self.offsets[name] = o
    end
    local step = VRMod.OFFSET_SPEED * dt / 1000
    local limit = VRMod.OFFSET_LIMIT
    for action, _ in pairs(self.offsetHeld) do
        local axis = VRMod.OFFSET_ACTIONS[action]
        o[axis[1]] = math.max(-limit, math.min(limit, o[axis[1]] + axis[2] * step))
    end
    self.offsetDirty = true
    self:showOffset(name, true)
end

---------------------------------------------------------------------------------------------------

-- The engine runs its upscalers (DLSS, FSR, XeSS, also as DLAA/native AA) and frame generation for
-- display plane 0 only. With any of them on, both eyes cannot be rendered in one frame
-- (displayPlanes=4); the bridge then alternates eyes. Returns the name of the first one that is on.
function VRMod.getPlaneBlocker(allowDlss)
    -- allowDlss: the bridge gives each eye its own DLSS history (fs25vr.ini dlssStereo), so DLSS
    -- Super Resolution and DLAA may stay on; DLSS frame generation still blocks.
    -- A setting this game has (its enum exists) but whose state cannot be read counts as on: two-plane
    -- rendering is only used when every one of them is known to be off.
    local function state(enum, getter, offValue)
        if enum == nil then
            return "off"  -- not in this game version
        end
        if getter == nil or offValue == nil then
            return "unknown"
        end
        local ok, value = pcall(getter)
        if not ok or value == nil then
            return "unknown"
        end
        return value ~= offValue and "on" or "off"
    end
    local checks = {
        {"DLSS", (not allowDlss) and DLSSQuality or nil, getDLSSQuality, DLSSQuality ~= nil and DLSSQuality.OFF or nil},
        {"XeSS", XeSSQuality, getXeSSQuality, XeSSQuality ~= nil and XeSSQuality.OFF or nil},
        {"FSR 3/4", FidelityFxSR30Quality, getFidelityFxSR30Quality, FidelityFxSR30Quality ~= nil and FidelityFxSR30Quality.OFF or nil},
        {"FSR 1", FidelityFxSRQuality, getFidelityFxSRQuality, FidelityFxSRQuality ~= nil and FidelityFxSRQuality.OFF or nil},
    }
    -- frame generation shares one enum: a backend exists when its getter does (the getter stands in
    -- for the enum); its state is unknown if the getter fails or the OFF constant is missing
    local fi = FrameInterpolationMode
    local fiOff = fi ~= nil and fi.FRAME_INTERPOLATION_OFF or nil
    for _, g in ipairs({{"DLSS", getDLSSFrameInterpolation}, {"XeSS", getXeSSFrameInterpolation},
        {"FSR", getFidelityFxSR30FrameInterpolation}}) do
        table.insert(checks, {g[1] .. " frame generation", g[2], g[2], fiOff})
    end
    for _, c in ipairs(checks) do
        local s = state(c[2], c[3], c[4])
        if s == "on" then
            return c[1]
        elseif s == "unknown" then
            return c[1] .. " (setting unreadable)"
        end
    end
    local aa = PostProcessAntiAliasing
    if aa ~= nil then
        local ok, value = false, nil
        if getPostProcessAntiAliasing ~= nil then
            ok, value = pcall(getPostProcessAntiAliasing)
        end
        if not ok or value == nil then
            return "anti-aliasing (setting unreadable)"
        end
        if value ~= aa.OFF and value ~= aa.TAA and not (allowDlss and value == aa.DLAA) then
            return "anti-aliasing other than TAA (DLAA/FSR/XeSS)"
        end
    end
    return nil
end

function VRMod:updatePlaneBlocker()
    if self.api.setStereoBlocked == nil or self.api.displayPlanes == nil or self.api.displayPlanes() ~= 4 then
        return
    end
    -- every frame (a few cheap engine getters): closing the settings menu must not render even one
    -- two-plane frame with an upscaler that was just turned on
    local allowDlss = self.api.dlssStereo ~= nil and self.api.dlssStereo() > 0
    local blocker = VRMod.getPlaneBlocker(allowDlss)
    if blocker ~= self.planeBlocker or self.planeBlockerChecked == nil then
        self.planeBlocker = blocker
        self.planeBlockerChecked = true
        local inUse = self.api.setStereoBlocked(blocker ~= nil)
        if blocker ~= nil then
            log("both-eye rendering blocked by %s; eyes alternate", blocker)
            self:showMessage("VR: turn " .. blocker .. " off to render both eyes in one frame")
        elseif inUse then
            log("both eyes render in one frame")
            self:showMessage("VR: both eyes in one frame", true)
        end
    end
end

function VRMod:update(dt)
    if self.api == nil then
        return
    end
    local running = self.api.isRunning()
    if running ~= self.wasRunning then
        self.wasRunning = running
        self:showMessage(running and "VR active" or "VR headset inactive")
        if not running then
            self:restoreFrameLimiter()
            self:restoreSSAO()
        end
    end
    if running then
        -- The game's own frame cap fights the headset's pacing: a 60 fps cap under 90 Hz
        -- pacing makes every frame miss a refresh and lands on 45 fps. The headset paces the
        -- game while VR runs; re-applied periodically in case the game sets it again.
        self.limiterTimer = (self.limiterTimer or 0) - dt
        if self.limiterTimer <= 0 then
            self.limiterTimer = 2000
            setFramerateLimiter(false, 0)
            self.limiterOverridden = true
        end
        self:updateSSAO()
        self:updatePlaneBlocker()
    end
    self:updateHud(running and self:isStereoAllowed())
    -- the HUD element rectangles for the split HUD panels (only while the HUD is on its layer)
    VRMod.hudRectsActive = running and self:isStereoAllowed() and self:hudOnLayer() and self.api.setHudRect ~= nil
    if VRMod.hudRectsActive then
        self:hookHudRects()
    end
    self:updateOffset(dt)

    -- leaving stereo (menus, toggle): give the camera its normal projection back
    -- (also when the headset stops: the bridge no longer renders, so the game's projection must return)
    if not self:isStereoAllowed() or not running then
        VRMod.crosshairDX, VRMod.crosshairDY = 0, 0
        for cam, s in pairs(self.cams) do
            if s.applied or s.projApplied then
                self:restoreCamera(cam, true)
            end
        end
    end
    if self.messageText ~= nil then
        self.messageTime = self.messageTime - dt
        if self.messageTime <= 0 then
            self.messageText = nil
        end
    end
end

function VRMod:draw()
    if self.api == nil then
        return
    end
    -- While the bridge calibrates its frame latency, stamp (frame mod 4) into the top-left pixels
    -- (red = bit 0, green = bit 1, blue = marker present). The bridge reads it back from the
    -- presented image. Lasts a second or two after VR starts.
    if self.markerFrame ~= nil then
        if self.markerOverlay ~= nil and self.markerOverlay ~= 0 and self.api.calibrating() then
            local f = math.floor(self.markerFrame) % 4
            setOverlayColor(self.markerOverlay, f % 2, math.floor(f / 2), 1, 1)
            local w, h = 8 / g_screenWidth, 8 / g_screenHeight
            renderOverlay(self.markerOverlay, 0, 1 - h, w, h)
        end
        self.markerFrame = nil
    end
    if self.messageText ~= nil then
        setTextAlignment(RenderText.ALIGN_CENTER)
        setTextBold(true)
        renderText(0.5, 0.6, 0.025, self.messageText)
        setTextBold(false)
        setTextAlignment(RenderText.ALIGN_LEFT)
    end
end

function VRMod:keyEvent(unicode, sym, modifier, isDown)
end

-- Key actions (VRMod.KEY_ACTIONS), registered with the head offset actions
function VRMod:onRecenterAction()
    if self.api ~= nil then
        self.api.recenter()
        self:showMessage("VR view recentred")
    end
end

function VRMod:onProjectionAction()
    if self.api ~= nil and self.api.setSymmetric ~= nil then
        VRMod.symmetric = not VRMod.symmetric
        self.api.setSymmetric(VRMod.symmetric)
        self:showMessage(VRMod.symmetric and "Projection: centred" or "Projection: off-centre (exact)")
    end
end

function VRMod:onHudAction()
    if self.api ~= nil then
        VRMod.hideHud = not self:hudHiddenInVr()
        self:showMessage(VRMod.hideHud and "HUD hidden in VR" or "HUD shown in VR")
    end
end

function VRMod:onSsaoAction()
    if self.api ~= nil then
        VRMod.forceSAO = not VRMod.forceSAO
        self:showMessage(VRMod.forceSAO and "Ambient occlusion: SAO" or "Ambient occlusion: game setting")
    end
end

function VRMod:onToggleAction()
    if self.api ~= nil then
        self.enabled = not self.enabled
        self:showMessage(self.enabled and "VR camera on" or "VR camera off (flat screen)")
    end
end

function VRMod:onSettingsAction()
    if VRSettingsScreen ~= nil and VRSettingsScreen.INSTANCE ~= nil and not g_gui:getIsGuiVisible() then
        VRSettingsScreen.show()
    end
end

function VRMod:mouseEvent(posX, posY, isDown, isUp, button)
end

function VRMod:showMessage(text, quiet)
    if not quiet then
        log("%s", text)
    end
    self.messageText = text
    self.messageTime = 2500
end

addModEventListener(VRMod)
