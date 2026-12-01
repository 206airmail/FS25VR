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
    FS25VR_VRMODE = "onVrModeAction",
    FS25VR_HUD = "onHudAction",
    FS25VR_SSAO = "onSsaoAction",
    FS25VR_PROJECTION = "onProjectionAction",
    FS25VR_SETTINGS = "onSettingsAction",
    FS25VR_SCREENSHOT = "onScreenshotAction",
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
-- HUD parts (#24): with the HUD on its own layer and hudSplit on, every part of the HUD gets its own
-- panel: each HUD display (HUDDisplay instances and the other displays of g_currentMission.hud) and
-- each mod's drawing (its g_modEventListeners draw, and functions it appends or prepends to the HUD's
-- or the mission's draw functions with Utils, #33). While one of them draws, the screen-space bounds
-- of its render calls (renderOverlay, renderText, drawFilledRect, drawLine2D) are collected, clipped
-- to the 2D mask while one is set (the minimap draws the whole map behind its mask, #32); that box
-- goes to the bridge (vr.setHudRect, screen coordinates) as the part's rectangle for the frame. The
-- bridge pads, holds and merges them and cuts them out of the centre panel; whatever is drawn
-- outside any part (or by code that is not wrapped) stays on the centre panel, so nothing is lost.
-- Each part has a stable key (its class name, or "<mod name>.draw": one part per mod) under which the bridge
-- saves its placement (hudLayout.xml). The move / resize API for the controllers (#14):
-- VRMod:getHudPlacement / setHudPlacement / saveHudLayout / resetHudLayout, by key ("centre" is the
-- centre panel).

local hudParts = {
    frame = 0,          -- frame counter (see hudFrame; a part's boxes belong to one frame)
    loop = nil,         -- g_updateLoopIndex of the current frame
    depth = 0,          -- > 0 while an attributed draw runs (nested draws belong to the outer part)
    wrapped = setmetatable({}, {__mode = "k"}),  -- object -> its part (draw wrapped)
    keyCount = {},      -- key -> instances seen (a second instance of a class gets "#2")
    idCache = {},       -- key -> bridge part id (false: none)
    installed = false,  -- the render function wrappers: true, or "failed"
    probe = 0,          -- self-check stage (see checkRenderHits)
    probeDraws = 0, probeHits = 0,
}
local huge = math.huge
-- the current part's bounds (screen coordinates, origin bottom left) and render calls seen
local bx0, by0, bx1, by1, hits = huge, huge, -huge, -huge, 0
-- text state, tracked through the setters (the game resets these after use)
local textAlign, textVAlign, textWrap, textBold = 0, 0, 0, false
local measureW, measureH, measureCount = {}, {}, 0
-- the 2D mask (set2DMaskFromTexture): while one is set, nothing shows outside its rectangle
local maskOn, mx0, my0, mx1, my1 = false, 0, 0, 0, 0
-- A mod part's separate groups (a mod may draw in several places, e.g. next to the speed meter and
-- under the clock): render calls further than kBoxGap from every group start a new one, up to
-- kMaxBoxes; each group is its own part ("<key>", "<key>#2", ...), numbered by where it was last frame.
local kBoxGap, kMaxBoxes = 0.05, 3
local multi, curPart = false, nil

-- The distance between two rectangles (0 when they touch or overlap)
local function gap(x0, y0, x1, y1, bx0_, by0_, bx1_, by1_)
    return math.max(bx0_ - x1, x0 - bx1_, by0_ - y1, y0 - by1_, 0)
end

-- A part's boxes live on the part (part.cur[1..part.n], each {x0, y0, x1, y1, slot}) with the frame they
-- belong to, so several draw calls in one frame add to them. A group's slot (its number) is the one
-- whose box in an earlier frame (part.prev[slot]) is nearest to it, not its draw order, so a group keeps
-- its number when another is hidden.
-- A frame starts at the first attributed or wrapped call (or update) with a new g_updateLoopIndex, which
-- advances while the game is paused too (the mods' update does not): the attribution state is reset (a draw
-- that raised an error never reached its end), and a part's boxes belong to one frame.
local function hudFrame()
    local loop = g_updateLoopIndex or 0
    if hudParts.loop == loop then
        return
    end
    hudParts.loop = loop
    hudParts.frame = hudParts.frame + 1
    if hudParts.depth > 0 and curPart ~= nil then
        curPart.n = 0  -- (the failed draw's partial boxes)
    end
    hudParts.depth = 0
    maskOn, multi, curPart = false, false, nil
end

local function startFrame(part)
    local frame = hudParts.frame
    if part.frame == frame then
        return
    end
    part.frame = frame
    if part.cur == nil then
        part.cur, part.prev, part.ids = {}, {}, part.ids or {}
        for i = 1, kMaxBoxes do
            part.cur[i] = {0, 0, 0, 0, 0}
            part.prev[i] = {0, 0, 0, 0, false}
        end
    end
    for i = 1, part.n or 0 do
        local b = part.cur[i]
        local p = part.prev[b[5]]
        if p ~= nil then
            p[1], p[2], p[3], p[4], p[5] = b[1], b[2], b[3], b[4], true
        end
    end
    part.n = 0
end

local function newBox(part, x0, y0, x1, y1)
    local n = part.n + 1
    part.n = n
    local b = part.cur[n]
    b[1], b[2], b[3], b[4], b[5] = x0, y0, x1, y1, 0  -- (slot: assignSlots)
end

-- Gives every box of the frame its slot: the nearest pairs of box and earlier box (within 2 * kBoxGap)
-- first, whatever the draw order; then the rest take a never used slot, then a stale one.
local function assignSlots(part)
    local n = part.n or 0
    -- (a box that already has its slot, from an earlier draw call of this frame, keeps it: its rect went to the bridge)
    local slotOf, taken = {}, {}
    for i = 1, n do
        local k = part.cur[i][5]
        if k > 0 then
            slotOf[i], taken[k] = k, true
        end
    end
    while true do
        local bi, bs, bd, bc = nil, nil, 2 * kBoxGap, huge
        for i = 1, n do
            if slotOf[i] == nil then
                local b = part.cur[i]
                for s = 1, kMaxBoxes do
                    local p = part.prev[s]
                    if not taken[s] and p[5] then
                        local d = gap(b[1], b[2], b[3], b[4], p[1], p[2], p[3], p[4])
                        -- (ties: the nearer centres)
                        local c = math.abs((b[1] + b[3] - p[1] - p[3]) * 0.5) + math.abs((b[2] + b[4] - p[2] - p[4]) * 0.5)
                        if d < bd or (d <= bd and c < bc) then
                            bi, bs, bd, bc = i, s, d, c
                        end
                    end
                end
            end
        end
        if bi == nil then
            break
        end
        slotOf[bi], taken[bs] = bs, true
    end
    for i = 1, n do
        if slotOf[i] == nil then
            local pick = nil
            for s = 1, kMaxBoxes do
                if not taken[s] and not part.prev[s][5] then
                    pick = s
                    break
                end
            end
            for s = 1, kMaxBoxes do
                if pick == nil and not taken[s] then
                    pick = s
                end
            end
            slotOf[i], taken[pick] = pick, true
        end
    end
    for i = 1, n do
        part.cur[i][5] = slotOf[i]
    end
end

local function addBox(x0, y0, x1, y1)
    local part = curPart
    local best, bestD = nil, huge
    for i = 1, part.n do
        local b = part.cur[i]
        local d = gap(x0, y0, x1, y1, b[1], b[2], b[3], b[4])
        if d < bestD then
            best, bestD = i, d
        end
    end
    if best == nil or (bestD > kBoxGap and part.n < kMaxBoxes) then
        newBox(part, x0, y0, x1, y1)
        return
    end
    local b = part.cur[best]
    if x0 < b[1] then b[1] = x0 end
    if y0 < b[2] then b[2] = y0 end
    if x1 > b[3] then b[3] = x1 end
    if y1 > b[4] then b[4] = y1 end
end

local function extend(x0, y0, x1, y1)
    if x1 < x0 then x0, x1 = x1, x0 end
    if y1 < y0 then y0, y1 = y1, y0 end
    if maskOn then
        if x0 < mx0 then x0 = mx0 end
        if y0 < my0 then y0 = my0 end
        if x1 > mx1 then x1 = mx1 end
        if y1 > my1 then y1 = my1 end
        if x1 <= x0 or y1 <= y0 then
            hits = hits + 1  -- (a render call all the same, for the self-check)
            return           -- all of it hidden by the mask
        end
    end
    if x0 < bx0 then bx0 = x0 end
    if y0 < by0 then by0 = y0 end
    if x1 > bx1 then bx1 = x1 end
    if y1 > by1 then by1 = y1 end
    hits = hits + 1
    if multi then
        addBox(x0, y0, x1, y1)
    end
end

-- The real global table: render functions are replaced there (this mod's environment only
-- inherits from it).
local function realGlobals()
    local mt = getmetatable(_G)
    if type(mt) == "table" and type(mt.__index) == "table" then
        return mt.__index
    end
    return _G
end

local function textBounds(o, x, y, size, text)
    if type(text) ~= "string" then
        text = tostring(text)
    end
    -- (bold and the wrap width change the measures)
    local key = (textBold and -1 or 1) * (size + textWrap * 1024)
    local ws, hs = measureW[key], measureH[key]
    if ws == nil then
        ws, hs = {}, {}
        measureW[key], measureH[key] = ws, hs
    end
    local w, h = ws[text], hs[text]
    if w == nil then
        w = o.getTextWidth ~= nil and o.getTextWidth(size, text) or 0
        h = o.getTextHeight ~= nil and o.getTextHeight(size, text) or size
        if type(w) ~= "number" then w = 0 end
        if type(h) ~= "number" or h < size then h = size end
        measureCount = measureCount + 1
        if measureCount > 4000 then  -- (changing texts: start over now and then)
            measureW, measureH, measureCount = {}, {}, 0
        end
        ws[text], hs[text] = w, h
    end
    if textWrap > 0 and w > textWrap then
        w = textWrap
    end
    local RT = RenderText or {}
    local x0 = x
    if textAlign == RT.ALIGN_CENTER then
        x0 = x - w * 0.5
    elseif textAlign == RT.ALIGN_RIGHT then
        x0 = x - w
    end
    local top
    if textVAlign == RT.VERTICAL_ALIGN_TOP then
        top = y
    elseif textVAlign == RT.VERTICAL_ALIGN_MIDDLE then
        top = y + h * 0.5
    elseif textVAlign == RT.VERTICAL_ALIGN_BOTTOM then
        top = y + h
    else  -- baseline: the first line's ascent above y, further lines below
        top = y + size * 0.85
    end
    extend(x0, top - h - size * 0.25, x0 + w, top)
end

-- Wraps the global render functions once: they add to the current part's bounds while one draws
-- (depth > 0), and only pass the call on otherwise.
function VRMod:installRenderWrappers()
    if hudParts.installed ~= false then
        return hudParts.installed == true
    end
    hudParts.installed = "failed"  -- until it worked
    local G = realGlobals()
    local o = {}
    for _, name in ipairs({"renderOverlay", "renderText", "drawFilledRect", "drawLine2D", "setTextAlignment",
        "setTextVerticalAlignment", "setTextWrapWidth", "setTextBold", "getTextWidth", "getTextHeight"}) do
        if type(G[name]) ~= "function" then
            log("HUD parts: %s not found, HUD parts off", name)
            return false
        end
        o[name] = G[name]
    end
    -- (optional: without it, a masked draw counts its whole overlay)
    local set2DMask = G.set2DMaskFromTexture
    if type(set2DMask) == "function" then
        o.set2DMaskFromTexture = set2DMask
    end
    textAlign = RenderText ~= nil and RenderText.ALIGN_LEFT or 0
    textVAlign = RenderText ~= nil and RenderText.VERTICAL_ALIGN_BASELINE or 0
    local renderOverlay, renderText, drawFilledRect, drawLine2D = o.renderOverlay, o.renderText, o.drawFilledRect, o.drawLine2D
    local setTextAlignment, setTextVerticalAlignment, setTextWrapWidth, setTextBold =
        o.setTextAlignment, o.setTextVerticalAlignment, o.setTextWrapWidth, o.setTextBold
    local wrappers = {
        renderOverlay = function(id, x, y, w, h)
            if hudParts.depth > 0 and type(x) == "number" and type(y) == "number" and type(w) == "number" and type(h) == "number" then
                extend(x, y, x + w, y + h)
            end
            return renderOverlay(id, x, y, w, h)
        end,
        renderText = function(x, y, size, text)
            if hudParts.depth > 0 and type(x) == "number" and type(y) == "number" and type(size) == "number" and size > 0 then
                textBounds(o, x, y, size, text)
            end
            return renderText(x, y, size, text)
        end,
        drawFilledRect = function(x, y, w, h, ...)
            if hudParts.depth > 0 and type(x) == "number" and type(y) == "number" and type(w) == "number" and type(h) == "number" then
                extend(x, y, x + w, y + h)
            end
            return drawFilledRect(x, y, w, h, ...)
        end,
        drawLine2D = function(x1, y1, x2, y2, width, ...)
            if hudParts.depth > 0 and type(x1) == "number" and type(y1) == "number" and type(x2) == "number" and type(y2) == "number" then
                local t = type(width) == "number" and width or 0
                extend(math.min(x1, x2) - t, math.min(y1, y2) - t, math.max(x1, x2) + t, math.max(y1, y2) + t)
            end
            return drawLine2D(x1, y1, x2, y2, width, ...)
        end,
        setTextAlignment = function(a, ...)
            textAlign = a
            return setTextAlignment(a, ...)
        end,
        setTextVerticalAlignment = function(a, ...)
            textVAlign = a
            return setTextVerticalAlignment(a, ...)
        end,
        setTextWrapWidth = function(w, ...)
            textWrap = type(w) == "number" and w == w and w > -huge and w < huge and w or 0
            return setTextWrapWidth(w, ...)
        end,
        setTextBold = function(b, ...)
            textBold = b and true or false
            return setTextBold(b, ...)
        end,
    }
    if o.set2DMaskFromTexture ~= nil then
        -- set2DMaskFromTexture(texture, ?, x, y, w, h); texture 0 turns the mask off
        wrappers.set2DMaskFromTexture = function(...)
            local id, _, x, y, w, h = ...
            if id ~= nil and id ~= 0 and type(x) == "number" and type(y) == "number" and type(w) == "number" and
                type(h) == "number" and w > 0 and h > 0 then
                maskOn, mx0, my0, mx1, my1 = true, x, y, x + w, y + h
            else
                maskOn = false
            end
            return set2DMask(...)
        end
    end
    local ok, err = pcall(function()
        for name, fn in pairs(wrappers) do
            G[name] = fn
        end
    end)
    if not ok then
        -- (put back what was replaced; the HUD then stays on the centre panel)
        for name, fn in pairs(o) do
            pcall(function() G[name] = fn end)
        end
        log("HUD parts: could not wrap the render functions (%s), HUD parts off", tostring(err))
        return false
    end
    hudParts.installed = true
    log("HUD parts: render functions wrapped")
    return true
end

-- The bridge's id for a part key (registered on first use; the bridge reads keys as byte values)
function VRMod:getHudPartId(key)
    local id = hudParts.idCache[key]
    if id == nil then
        id = false
        -- (a longer key has no panel: never two parts under one truncated key)
        if self.api ~= nil and self.api.hudPart ~= nil and type(key) == "string" and key ~= "" and #key <= 96 then
            local n = self.api.hudPart(string.byte(key, 1, -1))
            if type(n) == "number" and n >= 0 then
                id = n
            end
        end
        hudParts.idCache[key] = id
    end
    return id or nil
end

function VRMod:getHudPlacement(key)
    local id = self:getHudPartId(key)
    if id == nil or self.api.hudPlacement == nil then
        return nil
    end
    return self.api.hudPlacement(id)
end

-- live, not saved (saveHudLayout writes them all); scale nil keeps the panel's scale
function VRMod:setHudPlacement(key, yaw, pitch, scale)
    local id = self:getHudPartId(key)
    if id == nil or self.api.setHudPlacement == nil then
        return false
    end
    if scale == nil then
        return self.api.setHudPlacement(id, yaw, pitch)
    end
    return self.api.setHudPlacement(id, yaw, pitch, scale)
end

function VRMod:saveHudLayout()
    return self.api ~= nil and self.api.saveHudLayout ~= nil and self.api.saveHudLayout() or false
end

function VRMod:resetHudLayout()
    return self.api ~= nil and self.api.resetHudLayout ~= nil and self.api.resetHudLayout() or false
end

-- End of an attributed draw: its bounds to the bridge; passes the draw's results on.
local function finishPart(part, ...)
    hudParts.depth = 0
    if part.multi then
        multi = false
        assignSlots(part)
        for i = 1, part.n or 0 do
            local b = part.cur[i]
            local slot = b[5]
            local id = part.ids[slot]
            if id == nil then
                id = VRMod:getHudPartId(slot == 1 and part.key or (part.key .. "#" .. slot)) or false
                part.ids[slot] = id
            end
            if id and b[3] > b[1] and b[4] > b[2] then
                VRMod.api.setHudRect(id, b[1], b[2], b[3] - b[1], b[4] - b[2])
            end
        end
    elseif bx1 > bx0 and by1 > by0 and part.id ~= false then
        if part.id == nil then
            part.id = VRMod:getHudPartId(part.key) or false
        end
        if part.id then
            VRMod.api.setHudRect(part.id, bx0, by0, bx1 - bx0, by1 - by0)
        end
    end
    if part.game and g_currentMission ~= nil and g_currentMission.hud ~= nil and g_currentMission.hud.isVisible then
        hudParts.probeDraws = hudParts.probeDraws + 1
        hudParts.probeHits = hudParts.probeHits + hits
    end
    return ...
end

-- draw(...) as part 'part' (the arguments and results pass through unchanged). No pcall: a mod's error
-- is raised from its own stack; the next frame (hudFrame) resets the attribution, and that
-- frame's draw loses its bounds.
local function attributed(part, draw, ...)
    if not VRMod.hudRectsActive then
        return draw(...)
    end
    hudFrame()
    if hudParts.depth > 0 then
        return draw(...)
    end
    hudParts.depth = 1
    bx0, by0, bx1, by1, hits = huge, huge, -huge, -huge, 0
    maskOn, multi = false, part.multi == true
    curPart = nil
    if multi then
        startFrame(part)
        curPart = part
    end
    return finishPart(part, draw(...))
end

-- One part per mod, for all of its drawing (key "<mod name>.draw"; its separate groups "#2", "#3")
local function modPart(key)
    hudParts.modParts = hudParts.modParts or {}
    local part = hudParts.modParts[key]
    if part == nil then
        part = {key = key, game = false, multi = true, ids = {}}
        hudParts.modParts[key] = part
    end
    return part
end

-- Wraps obj.draw (once per object) as part 'key', or as the shared part 'shared'. game: a game
-- display (for the self-check). dynamic: obj's own draw is looked up on its class at each call
-- (HUDDisplay instances).
local function wrapDraw(obj, key, game, dynamic, shared)
    if type(obj) ~= "table" or hudParts.wrapped[obj] ~= nil or type(obj.draw) ~= "function" or
        (shared == nil and type(key) ~= "string") then
        return
    end
    local part = shared
    if part == nil then
        local n = (hudParts.keyCount[key] or 0) + 1
        hudParts.keyCount[key] = n
        part = {key = n > 1 and (key .. "#" .. n) or key, game = game}
    end
    hudParts.wrapped[obj] = part
    local own = rawget(obj, "draw")
    if dynamic and own == nil then
        local base = obj.draw
        obj.draw = function(o, ...)
            local cls = getmetatable(o)
            local draw = type(cls) == "table" and cls.draw or nil
            if type(draw) ~= "function" and type(cls) == "table" and type(cls.__index) == "table" then
                draw = cls.__index.draw
            end
            if type(draw) ~= "function" then
                draw = base
            end
            return attributed(part, draw, o, ...)
        end
    else
        local draw = obj.draw
        obj.draw = function(o, ...)
            return attributed(part, draw, o, ...)
        end
    end
end

local function classKey(obj)
    if ClassUtil ~= nil and ClassUtil.getClassNameByObject ~= nil then
        local ok, name = pcall(ClassUtil.getClassNameByObject, obj)
        if ok and type(name) == "string" and name ~= "" then
            return name
        end
    end
    return nil
end

-- HUDDisplay instances, as they are created (also ones a mod makes): wrapped once their class is
-- known (the subclass's new has set the metatable before calling HUDDisplay.new)
if HUDDisplay ~= nil and type(HUDDisplay.new) == "function" then
    local new = HUDDisplay.new
    HUDDisplay.new = function(...)
        local obj = new(...)
        -- (no bridge: MP client, dedicated server, bridge missing: nothing is wrapped)
        if type(obj) == "table" and VRMod.api ~= nil then
            local key = classKey(obj)
            if key ~= nil then
                wrapDraw(obj, key, true, true)
            end
        end
        return obj
    end
end

-- The mod a listener belongs to: the mod whose environment (_G[mod name]) holds it
local function listenerMod(listener)
    local G = realGlobals()
    if g_modIsLoaded ~= nil then
        for modName, _ in pairs(g_modIsLoaded) do
            local env = type(modName) == "string" and rawget(G, modName) or nil
            if type(env) == "table" then
                for k, v in pairs(env) do
                    if v == listener and type(k) == "string" then
                        return modName
                    end
                end
            end
        end
    end
    return nil
end

-- Mods drawing from the HUD's or the mission's draw functions (#33; e.g. FS25_EnhancedVehicle appends
-- its HUD to HUD.drawControlledEntityHUD): Utils.appendedFunction / prependedFunction on one of them
-- wrap the mod's function as that mod's part. The game's function runs outside it as before (its
-- displays keep their own parts). overwrittenFunction is left alone: the mod's function calls the
-- game's there, so the game's displays would become the mod's part.
local ownModName = g_currentModName

-- The draw functions mods hook (function -> name; and what those hooks return, so chains are seen)
local function hookTargets()
    local t = hudParts.hookTargets
    if t == nil then
        t = setmetatable({}, {__mode = "k"})
        hudParts.hookTargets = t
        if type(HUD) == "table" then
            for k, v in pairs(HUD) do
                if type(k) == "string" and type(v) == "function" and string.sub(k, 1, 4) == "draw" then
                    t[v] = "HUD." .. k
                end
            end
        end
        for _, name in ipairs({"BaseMission", "FSBaseMission", "Mission00"}) do
            local cls = rawget(realGlobals(), name)
            local fn = type(cls) == "table" and cls.draw or nil
            if type(fn) == "function" and t[fn] == nil then
                t[fn] = name .. ".draw"
            end
        end
    end
    return t
end

-- whether 'where' (a chunk position) is in mod 'name''s folder (or zip)
local function inModFolder(where, name)
    local i = string.find(where, name, 1, true)
    while i ~= nil do
        local before, after = string.sub(where, i - 1, i - 1), string.sub(where, i + #name, i + #name)
        if (before == "/" or before == "\\") and (after == "/" or after == "\\" or after == ".") then
            return true
        end
        i = string.find(where, name, i + 1, true)
    end
    return false
end

-- The mod whose code called the hook: the first caller up the stack whose script is in a mod's
-- folder (release builds have no debug library; error's position prefix names the chunk).
local function callerMod()
    if type(g_modIsLoaded) ~= "table" then
        return nil
    end
    local dirs = type(g_modNameToDirectory) == "table" and g_modNameToDirectory or {}
    for level = 2, 12 do
        local _, where = pcall(error, "", level)
        if type(where) == "string" and where ~= "" then
            -- the mod whose folder (g_modNameToDirectory) the chunk is in; else by its name in the
            -- path; the longest match wins (a mod's folder inside another's path)
            local found, foundLen, byName, byNameLen = nil, 0, nil, 0
            for name, _ in pairs(g_modIsLoaded) do
                if type(name) == "string" and name ~= ownModName and name ~= VRMod.modName then
                    local dir = dirs[name]
                    if type(dir) == "string" and #dir > foundLen and string.find(where, dir, 1, true) then
                        found, foundLen = name, #dir
                    elseif #name > byNameLen and inModFolder(where, name) then
                        byName, byNameLen = name, #name
                    end
                end
            end
            if found ~= nil or byName ~= nil then
                return found or byName
            end
        end
    end
    return nil
end

-- Utils.appendedFunction / prependedFunction's newFunc, wrapped when oldFunc is a target
local function hookedDraw(oldFunc, newFunc)
    -- (no bridge: once loadMap found none, nothing is wrapped; before it, the wrapper is inert)
    if type(oldFunc) ~= "function" or type(newFunc) ~= "function" or (VRMod.api == nil and VRMod.enabled ~= nil) then
        return nil
    end
    local target = hookTargets()[oldFunc]
    if target == nil then
        return nil
    end
    local modName = callerMod()
    -- (a hook whose mod is not found: keyed by what it hooks)
    local part = modPart(modName ~= nil and (modName .. ".draw") or ("mods." .. target))
    log("HUD parts: %s draws from %s", part.key, target)
    return function(...)
        return attributed(part, newFunc, ...)
    end, target
end

if type(Utils) == "table" and g_dedicatedServer == nil then
    -- (overwrittenFunction's newFunc is not wrapped; its result stays a target for later hooks)
    local overwritten = Utils.overwrittenFunction
    if type(overwritten) == "function" then
        Utils.overwrittenFunction = function(oldFunc, newFunc, ...)
            local result = overwritten(oldFunc, newFunc, ...)
            local t = nil
            if type(oldFunc) == "function" and (VRMod.api ~= nil or VRMod.enabled == nil) then
                local ok, targets = pcall(hookTargets)
                t = ok and targets or hudParts.hookTargets
            end
            if t ~= nil and type(result) == "function" and oldFunc ~= nil and t[oldFunc] ~= nil then
                t[result] = t[oldFunc]
            end
            return result
        end
    end
    for _, name in ipairs({"appendedFunction", "prependedFunction"}) do
        local orig = Utils[name]
        if type(orig) == "function" then
            Utils[name] = function(oldFunc, newFunc, ...)
                local ok, fn, target = pcall(hookedDraw, oldFunc, newFunc)
                if not ok or fn == nil then
                    return orig(oldFunc, newFunc, ...)
                end
                local result = orig(oldFunc, fn, ...)
                if type(result) == "function" and hudParts.hookTargets ~= nil then
                    hudParts.hookTargets[result] = target  -- (a later hook on the hooked function)
                end
                return result
            end
        end
    end
end

-- Once per mission HUD, and when listeners are added: wraps the HUD's displays (those HUDDisplay.new
-- did not catch, e.g. the minimap) and every mod's draw.
function VRMod:hookHudParts()
    if not self:installRenderWrappers() then
        return
    end
    local hud = g_currentMission ~= nil and g_currentMission.hud or nil
    if hud ~= nil and hudParts.hud ~= hud then
        hudParts.hud = hud
        -- (its displays only: not the controlled vehicle or player it also holds)
        local function isDisplay(obj)
            if type(obj.isa) ~= "function" then
                return false
            end
            for _, cls in ipairs({HUDDisplay, HUDElement}) do
                local ok, yes = pcall(obj.isa, obj, cls)
                if ok and yes then
                    return true
                end
            end
            return false
        end
        for name, obj in pairs(hud) do
            if type(obj) == "table" and obj ~= hud and type(name) == "string" and hudParts.wrapped[obj] == nil and
                type(obj.draw) == "function" and isDisplay(obj) then
                wrapDraw(obj, classKey(obj) or ("hud." .. name), true, false)
            end
        end
    end
    local listeners = g_modEventListeners
    -- (again when the list changes, and every few seconds: a listener may be replaced in place)
    hudParts.listenerScan = (hudParts.listenerScan or 0) - 1
    if type(listeners) == "table" and (#listeners ~= hudParts.listenerCount or hudParts.listenerScan <= 0) then
        hudParts.listenerCount = #listeners
        hudParts.listenerScan = 300
        for _, listener in ipairs(listeners) do
            if listener ~= VRMod and type(listener) == "table" and hudParts.wrapped[listener] == nil and
                type(listener.draw) == "function" then
                local modName = listenerMod(listener)
                local key = modName == nil and classKey(listener) or nil
                if modName ~= nil then
                    wrapDraw(listener, nil, false, false, modPart(modName .. ".draw"))
                elseif key ~= nil then
                    wrapDraw(listener, key, false, false)
                else
                    hudParts.wrapped[listener] = false  -- no stable key: its drawing stays on the centre panel
                end
            end
        end
    end
end

-- Self-check, once: the game's displays must reach the wrapped functions. Luau can bind a script's
-- global functions when it is loaded (in a sandboxed environment); asking for the global
-- environment (getfenv) makes it look them up again. If that does not help either, the overlays
-- are measured through Overlay.render (texts outside them stay on the centre panel).
function VRMod:checkRenderHits()
    if hudParts.probe >= 3 or hudParts.probeDraws < 300 then
        return
    end
    local draws, seen = hudParts.probeDraws, hudParts.probeHits
    hudParts.probeDraws, hudParts.probeHits = 0, 0
    if seen > 0 then
        log("HUD parts: render calls seen (%d in %d display draws)", seen, draws)
        hudParts.probe = 3
    elseif hudParts.probe == 0 then
        hudParts.probe = 1
        log("HUD parts: no render calls seen in %d display draws; refreshing the global lookups", draws)
        pcall(getfenv, 0)
    else
        hudParts.probe = 3
        log("HUD parts: still no render calls seen; measuring overlays only (Overlay.render)")
        if Overlay ~= nil then
            for _, name in ipairs({"render", "draw"}) do
                local fn = Overlay[name]
                if type(fn) == "function" then
                    Overlay[name] = function(ov, ...)
                        if hudParts.depth > 0 and ov.visible and type(ov.x) == "number" and type(ov.width) == "number" then
                            local x, y = ov.x + (ov.offsetX or 0), ov.y + (ov.offsetY or 0)
                            extend(x, y, x + ov.width, y + (ov.height or 0))
                        end
                        return fn(ov, ...)
                    end
                end
            end
            local custom = Overlay.renderCustom
            if type(custom) == "function" then
                Overlay.renderCustom = function(ov, x, y, w, h, ...)
                    if hudParts.depth > 0 then
                        x = x or (ov.x or 0) + (ov.offsetX or 0)
                        y = y or (ov.y or 0) + (ov.offsetY or 0)
                        w, h = w or ov.width, h or ov.height
                        if type(x) == "number" and type(y) == "number" and type(w) == "number" and type(h) == "number" then
                            extend(x, y, x + w, y + h)
                        end
                    end
                    return custom(ov, x, y, w, h, ...)
                end
            end
        end
    end
end

-- A new mission's HUD numbers its displays' keys afresh (listeners keep theirs)
function VRMod:resetHudPartKeys()
    hudParts.keyCount = {}
    hudParts.hud = nil
    hudParts.listenerCount = nil
    VRMod.hudRectsActive = false
end

-- Each update: whether parts are collected this frame (also resets a draw that errored)
function VRMod:updateHudParts(active)
    hudFrame()
    hudParts.depth = 0
    maskOn, multi, curPart = false, false, nil  -- (the game turns its mask off after each masked draw)
    VRMod.hudRectsActive = active
    if active then
        self:hookHudParts()
        self:checkRenderHits()
    end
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
    self:resetHudPartKeys()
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
        self.api.recenter(true)  -- (true: automatic; the bridge skips it with runtimeCentre=1, the default)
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
        -- (switched off with the VR mode key: its own message is shown)
        if running or not self.vrModeOff then
            self:showMessage(running and "VR active" or "VR headset inactive")
        end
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
    -- the HUD parts' rectangles for their own panels (only while the HUD is on its layer, split)
    self:updateHudParts(running and self:isStereoAllowed() and self:hudOnLayer() and self.api.hudPart ~= nil and
        self.api.setHudRect ~= nil and self.api.hudSplit ~= nil and self.api.hudSplit())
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

-- Saves the next few headset frames exactly as the headset gets them (both eyes, spacewarp frames
-- included) as PNG files; the bridge logs the folder. No message on success: it would be in the shots.
function VRMod:onScreenshotAction()
    if self.api ~= nil and self.api.screenshot ~= nil then
        local ok, msg = self.api.screenshot()
        if ok then
            log("VR screenshot: %s", tostring(msg))
        else
            self:showMessage("VR screenshot not taken: " .. tostring(msg))
        end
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

-- VR mode (#10): VR off ends the headset session, and the game plays as without the mod on the
-- monitor (camera, HUD, frame limiter and ambient occlusion come back through update once the bridge
-- reports VR not running); VR on starts a new session. Local only: nothing is sent in multiplayer.
function VRMod:onVrModeAction()
    if self.api ~= nil and self.api.setVrEnabled ~= nil and self.api.vrEnabled ~= nil then
        local on = not self.api.vrEnabled()
        local usable = self.api.setVrEnabled(on)
        self.vrModeOff = not on
        if on and not usable then
            self:showMessage("VR cannot start again in this run (see fs25vr.log)")
        else
            self:showMessage(on and "VR on: starting the headset session" or "VR off: flat screen")
        end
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
