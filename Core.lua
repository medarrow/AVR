--[[ AVR - Augmented Virtual Reality for the 1.12 client.

	Draws lines, circles and markers on the 3D world by projecting world
	coordinates through a reconstruction of the game camera.

	What it needs from the client:
	  UnitPosition(unit)                 SuperWoW (x, y, z) and/or ClassicAPI
	                                     (west, north, z, map). World yards.
	  GetPlayerFacing()                  ClassicAPI, or the minimap arrow model.
	  SaveView(5) + cameraXxxD cvars     stock client; how the camera's pitch,
	                                     yaw and distance are read.

	Lua 5.0: no '#', no '%', handlers use this / event / arg1.
]]

AVR = {}
local AVR = AVR
AVR.version = "1.4.0"

local sin, cos, tan, abs, sqrt, floor = math.sin, math.cos, math.tan, math.abs, math.sqrt, math.floor
local PI = math.pi
local getn, tinsert, tremove = table.getn, table.insert, table.remove

local LINE_TEX = "Interface\\AddOns\\AVR\\Textures\\line"
local TRI_TEX = "Interface\\AddOns\\AVR\\Textures\\tri"

local NEAR = 0.3 -- near clip plane, yards

-- Limits on what one mesh may cost per frame; shared scenes come from other
-- players, so these are enforced at draw time, not trusted.
local MAX_SEGS = 128
local MAX_WIDTH = 20

-------------------------------------------------------------------------------
-- Settings and saved data
-------------------------------------------------------------------------------

local defaults = {
	enabled = true,
	lineWidth = 3,     -- screen units
	fillAlpha = 0.3,   -- fill opacity relative to the outline
	maxDistance = 200, -- yards; pinned marks further away are skipped
	yawSign = 1,
	pitchSign = 1,
	share = "auto",    -- drawings shared by others: auto / ask / never
	lock = false,      -- as raid leader: only you may share drawings
	lockAssists = false, -- ... and your assists
	markerIcons = true, -- raid marker icons above their ground circles
	-- pivotHeight, fov: nil = automatic
}

-- Height of the point the camera orbits, above the character's feet.
local raceHeight = {
	Human = 2.0, Dwarf = 1.5, NightElf = 2.3, Gnome = 1.0,
	Orc = 2.1, Scourge = 1.85, Tauren = 2.6, Troll = 2.2,
	Goblin = 1.1, BloodElf = 2.0, HighElf = 2.0,
}

function AVR:Print(msg)
	DEFAULT_CHAT_FRAME:AddMessage("|cff66ccffAVR|r: " .. tostring(msg))
end

function AVR:InitDB()
	if type(AVR_DB) ~= "table" then AVR_DB = {} end
	local db = AVR_DB
	if type(db.settings) ~= "table" then db.settings = {} end
	for k, v in pairs(defaults) do
		if db.settings[k] == nil then db.settings[k] = v end
	end
	if type(db.scenes) ~= "table" then db.scenes = {} end
	if getn(db.scenes) == 0 then
		tinsert(db.scenes, { name = "Default", visible = true, meshes = {} })
	end
	if not db.current or not db.scenes[db.current] then db.current = 1 end
	self.db = db
	self.settings = db.settings
end

-------------------------------------------------------------------------------
-- Scenes and meshes
-------------------------------------------------------------------------------

AVR.types = {}     -- mesh type name -> definition
AVR.typeOrder = {}
AVR.temps = {}     -- unsaved, timed meshes (API / tools)

--[[ def = {
	label    = "Circle",
	defaults = { radius = 8, ... },
	fields   = { { key = "radius", label = "Radius", kind = "number" }, ... },
	absolute = true,   -- mesh carries its own world coordinates (no anchor)
	alwaysFollow = true, -- always turns with the unit's facing (no Follow facing box)
	Draw     = function(m, x, y, z, facing) end,
	Summary  = function(m) return "8 yd" end,
} ]]
function AVR:RegisterMeshType(name, def)
	if not self.types[name] then tinsert(self.typeOrder, name) end
	self.types[name] = def
end

function AVR:GetScene()
	return self.db.scenes[self.db.current]
end

function AVR:NewScene(name)
	tinsert(self.db.scenes, { name = name or "Scene", visible = true, meshes = {} })
	self.db.current = getn(self.db.scenes)
	self:Changed()
	return self:GetScene()
end

function AVR:DeleteScene(index)
	index = index or self.db.current
	tremove(self.db.scenes, index)
	if getn(self.db.scenes) == 0 then
		tinsert(self.db.scenes, { name = "Default", visible = true, meshes = {} })
	end
	if self.db.current > getn(self.db.scenes) then self.db.current = getn(self.db.scenes) end
	self:Changed()
end

function AVR:FindScene(name)
	local lname = string.lower(name)
	for i, s in ipairs(self.db.scenes) do
		if string.lower(s.name) == lname then return i, s end
	end
end

-- Builds a mesh table of the given type; 'over' overrides the defaults.
function AVR:NewMesh(typeName, over)
	local def = self.types[typeName]
	if not def then return nil end
	local m = { type = typeName, r = 1, g = 0.82, b = 0, a = 0.9 }
	if def.defaults then
		for k, v in pairs(def.defaults) do m[k] = v end
	end
	if over then
		for k, v in pairs(over) do m[k] = v end
	end
	return m
end

-- Adds a mesh to the current scene (saved).
function AVR:AddMesh(typeName, over)
	local m = self:NewMesh(typeName, over)
	if not m then return nil end
	tinsert(self:GetScene().meshes, m)
	self:Changed()
	return m
end

-- Adds an unsaved mesh that disappears after 'duration' seconds (nil = until
-- ClearTemp or reload). Returns the mesh, which can be handed to RemoveTemp.
function AVR:AddTemp(typeName, over, duration)
	local m = self:NewMesh(typeName, over)
	if not m then return nil end
	if duration then m.expires = GetTime() + duration end
	tinsert(self.temps, m)
	return m
end

function AVR:RemoveTemp(m)
	for i = getn(self.temps), 1, -1 do
		if self.temps[i] == m then tremove(self.temps, i) end
	end
end

function AVR:ClearTemp()
	self.temps = {}
end

-- The options window hooks this to refresh itself.
function AVR:Changed()
	if self.RefreshGUI then self:RefreshGUI() end
	if self.SceneChanged then self:SceneChanged() end
end

-------------------------------------------------------------------------------
-- Units
-------------------------------------------------------------------------------

local groupUnits = {}
local groupDirty = true

function AVR:GroupUnits()
	if groupDirty then
		groupDirty = false
		for i = getn(groupUnits), 1, -1 do tremove(groupUnits, i) end
		local n = GetNumRaidMembers()
		if n > 0 then
			for i = 1, n do tinsert(groupUnits, "raid" .. i) end
		else
			for i = 1, GetNumPartyMembers() do tinsert(groupUnits, "party" .. i) end
		end
	end
	return groupUnits
end

local function IsToken(s)
	return s == "player" or s == "target" or s == "pet" or s == "mouseover"
		or s == "targettarget" or s == "pettarget"
		or s == "focus" or s == "focustarget"
		or string.find(s, "^nameplate%d+$") or string.find(s, "^0x%x+$")
		or string.find(s, "^party%d$") or string.find(s, "^raid%d+$")
		or string.find(s, "^partypet%d$") or string.find(s, "^raidpet%d+$")
end

-- Unit token for a token or a player name; nil when nobody matches right now.
function AVR:ResolveUnit(unit)
	if not unit or unit == "" then return nil end
	local l = string.lower(unit)
	if IsToken(l) then
		-- GUID tokens keep their original spelling for the client to parse
		if string.find(l, "^0x") then l = unit end
		if UnitExists(l) then return l end
		return nil
	end
	if l == string.lower(UnitName("player") or "") then return "player" end
	for _, u in ipairs(self:GroupUnits()) do
		local n = UnitName(u)
		if n and string.lower(n) == l then return u end
	end
	if UnitExists("target") and string.lower(UnitName("target") or "") == l then return "target" end
	return nil
end

--[[ World position of a unit: x (north), y (west), z, mapID.

	Two sources, tried in turn:
	  UnitPosition (global)        SuperWoW, or ClassicAPI when SuperWoW is
	                               absent. Answers for players at least.
	  C_PlayerInfo.UnitPosition    ClassicAPI. Any visible unit, NPCs too.

	Both were measured on the 1.12 client with SuperWoW and ClassicAPI
	(walking along a known facing): each returns north, west, z, mapID, in
	that order. ClassicAPI's docs give the order as west, north; the client
	does not, and swapping on that basis mirrors the world: drawings then
	turn the wrong way with the camera and spin double with the player.
]]
local function Pos(f, unit)
	local ok, x, y, z, map = pcall(f, unit)
	if not ok or type(x) ~= "number" or type(y) ~= "number" then return nil end
	if type(z) ~= "number" then z = nil end
	if type(map) ~= "number" then map = nil end
	return x, y, z, map
end

local function CapiPos(unit)
	local f = C_PlayerInfo and C_PlayerInfo.UnitPosition
	if not f then return nil end
	return Pos(f, unit)
end

function AVR:UnitPos(unit)
	if UnitPosition then
		local x, y, z, map = Pos(UnitPosition, unit)
		if x then return x, y, z, map end
	end
	return CapiPos(unit)
end

function AVR:HasPositions()
	return (UnitPosition or (C_PlayerInfo and C_PlayerInfo.UnitPosition)) and true or false
end

-- Map (continent / instance) the player is on, when ClassicAPI can say.
function AVR:CurrentMap()
	local _, _, _, map = CapiPos("player")
	return map
end

--[[ Height above the feet that the game camera orbits.

	ClassicAPI (newer builds) can report the real figure for a model through a
	ModelScene actor showing the player. Without it the per-race table in
	PivotHeight is the fallback.
]]
local pivotScene, pivotActor
local pivotValue, pivotNext = nil, 0

local function ProbePivot(dist)
	local now = GetTime()
	if now < pivotNext then return pivotValue end
	pivotNext = now + 1
	if pivotScene == false then return nil end
	if not pivotScene then
		local ok, scene = pcall(CreateFrame, "ModelScene", nil, UIParent)
		if not ok or not scene or not scene.CreateActor then
			pivotScene = false
			return nil
		end
		pivotScene = scene
		scene:SetWidth(1)
		scene:SetHeight(1)
		scene:SetPoint("BOTTOMLEFT", UIParent, "BOTTOMLEFT", 0, 0)
		scene:SetAlpha(0)
		local ok2, actor = pcall(scene.CreateActor, scene)
		if not ok2 or not actor or not actor.GetCameraPivotHeight or not actor.SetModelByUnit then
			pivotScene = false
			return nil
		end
		pivotActor = actor
		pcall(actor.SetModelByUnit, actor, "player")
	end
	local ok, h = pcall(pivotActor.GetCameraPivotHeight, pivotActor, dist or 10)
	if ok and type(h) == "number" and h > 0 then pivotValue = h end
	return pivotValue
end

-- Shapeshifts and the like change the model the camera follows.
function AVR:ResetPivotProbe()
	if pivotActor then pcall(pivotActor.SetModelByUnit, pivotActor, "player") end
	pivotValue, pivotNext = nil, 0
end

local minimapArrow
function AVR:GetFacing()
	if GetPlayerFacing then
		local ok, f = pcall(GetPlayerFacing)
		if ok and type(f) == "number" then return f, "GetPlayerFacing" end
	end
	if not minimapArrow and Minimap and Minimap.GetChildren then
		for _, child in ipairs({ Minimap:GetChildren() }) do
			if child.IsObjectType and child:IsObjectType("Model") and not child:GetName() then
				local ok, model = pcall(child.GetModel, child)
				if ok and type(model) == "string"
					and string.find(string.lower(model), "minimaparrow", 1, true) then
					minimapArrow = child
					break
				end
			end
		end
	end
	if minimapArrow then
		local ok, f = pcall(minimapArrow.GetFacing, minimapArrow)
		if ok and type(f) == "number" then return f, "minimap arrow" end
	end
	return nil
end

-------------------------------------------------------------------------------
-- Camera
-------------------------------------------------------------------------------

local C = { ok = false }
AVR.cam = C

-- Per-frame camera state, kept in upvalues for the projection hot path.
local camX, camY, camZ = 0, 0, 0
local fX, fY, fZ = 1, 0, 0 -- forward
local rX, rY, rZ = 0, -1, 0 -- right (horizontal unless CamInfo says otherwise)
local uX, uY, uZ = 0, 0, 1 -- up
local pScale = 1           -- screen units per unit of tan(angle)
local halfW, halfH = 512, 384
local scrW, scrH = 1024, 768

local function CVarNum(name)
	local ok, v = pcall(GetCVar, name)
	if ok and v then return tonumber(v) end
	return nil
end

-- Returns the height and where it came from: "manual", "model" or "race".
function AVR:PivotHeight()
	if self.settings.pivotHeight then return self.settings.pivotHeight, "manual" end
	local h = ProbePivot(C.dist)
	if h then return h, "model" end
	local _, race = UnitRace("player")
	return raceHeight[race or ""] or 2.0, "race"
end

-- UnitXP_SP3's camera offsets: side (yards, + = right), height (yards) and
-- tilt (added to the view direction's z, + = up). Read from its UXP_ cvars,
-- or from the settings table of older builds. All 0 without UnitXP.
function AVR:UnitXPCamera()
	local side = CVarNum("UXP_CameraHorizontalDisplacement")
	local up = CVarNum("UXP_CameraVerticalDisplacement")
	local tilt = CVarNum("UXP_CameraPitch")
	local xp = UnitXP_SP3_Addon
	if type(xp) == "table" then
		side = side or tonumber(xp.cameraHorizontalDisplacement)
		up = up or tonumber(xp.cameraHeight)
		tilt = tilt or tonumber(xp.cameraPitch)
	end
	return side or 0, up or 0, tilt or 0
end

-- Base field of view in radians, as the client stores it (1.5708 stock).
function AVR:BaseFov()
	local f = CVarNum("FoV") -- SuperWoW
	if f and f > 0.1 then
		if f > 3.2 then f = f * PI / 180 end
		return f
	end
	return 1.5708
end

-- Vertical field of view in radians.
function AVR:VerticalFov(aspect)
	if self.settings.fov then return self.settings.fov * PI / 180 end
	if C.source == "CamInfo" and C.fov then
		return C.fov / sqrt(1 + aspect * aspect)
	end
	-- The client derives the vertical angle from its base FoV like this,
	-- which keeps the diagonal roughly constant across aspect ratios.
	return self:BaseFov() / sqrt(1 + aspect * aspect)
end

--[[ Saves the live camera into view slot 5 and reads it back: distance,
	pitch, yaw.

	Which cvar letter belongs to slot 5 is not something the client
	documents (D or E). Until that is known, both letters are read before and
	after SaveView: the one SaveView changed is slot 5. The other one is a
	view the player saved and never changes within a frame.
]]
local viewLetters = { "E", "D" }

local function ViewKey(s)
	local d = CVarNum("cameraDistance" .. s)
	if not d then return nil end
	return d .. "/" .. (CVarNum("cameraPitch" .. s) or 0) .. "/" .. (CVarNum("cameraYaw" .. s) or 0)
end

function AVR:ReadView()
	local sfx = self.viewSuffix
	if sfx then
		SaveView(5)
		return CVarNum("cameraDistance" .. sfx) or 0,
			CVarNum("cameraPitch" .. sfx) or 0,
			CVarNum("cameraYaw" .. sfx) or 0
	end

	local before = {}
	for _, s in ipairs(viewLetters) do before[s] = ViewKey(s) or false end
	SaveView(5)
	local changed, nChanged, exists = nil, 0, nil
	for _, s in ipairs(viewLetters) do
		local after = ViewKey(s)
		if after then
			if not exists then exists = s end
			if after ~= before[s] then
				changed = s
				nChanged = nChanged + 1
			end
		end
	end
	if nChanged == 1 then self.viewSuffix = changed end
	-- Nothing changed: the camera matches what slot 5 already held. Keep the
	-- last guess, else the first letter that exists.
	local guess = self.viewSuffix or self.viewGuess or exists
	self.viewGuess = guess
	if not guess then return nil end
	return CVarNum("cameraDistance" .. guess) or 0,
		CVarNum("cameraPitch" .. guess) or 0,
		CVarNum("cameraYaw" .. guess) or 0
end

-- Sets the camera upvalues for an orbit camera: 'dist' behind the pivot
-- (px, py, pz) along the view direction, then UnitXP_SP3's offsets: side
-- (yards, + = right), height (yards) and tilt (added to the view
-- direction's z), the same steps as its editCamera.cpp, which skips first
-- person.
local function Basis(px, py, pz, dist, pitch, yaw, side, up, tilt)
	local cp, sp = cos(pitch), sin(pitch)
	local cy, sy = cos(yaw), sin(yaw)
	camX = px - cy * cp * dist
	camY = py - sy * cp * dist
	camZ = pz + sp * dist
	fX, fY, fZ = cy * cp, sy * cp, -sp
	rX, rY, rZ = sy, -cy, 0
	if dist >= 0.5 then
		camX, camY = camX + rX * side, camY + rY * side
		camZ = camZ + up
		if tilt ~= 0 then
			fZ = fZ + tilt
			local n = sqrt(fX * fX + fY * fY + fZ * fZ)
			fX, fY, fZ = fX / n, fY / n, fZ / n
		end
	end
	-- up = right x forward; right stays horizontal
	uX, uY, uZ = rY * fZ, -rX * fZ, rX * fY - rY * fX
end

-- Tangent of half the vertical view angle for the client's field of view
-- (CamInfo's fov) and aspect ratio: the client's vertical angle is
-- fov / sqrt(1 + aspect^2). Checked in game with avr.dll and SuperWoW's
-- CursorPosition.
local function TanHalfV(fov, aspect)
	return tan(fov * 0.5 / sqrt(1 + aspect * aspect))
end

--[[ The live camera from avr.dll (its CamInfo table; AVR's dll folder):
	position, forward, right and up as the game renders them, after
	collision, smoothing and UnitXP_SP3's offsets. The matrix's "right" row
	points to the screen's left, so it is negated. Returns true when the
	upvalues were set; false without the DLL or a camera.
]]
local function CamInfoBasis()
	local get = CamInfo and CamInfo.Get
	if type(get) ~= "function" then return false end
	local x, y, z, fx, fy, fz, rx, ry, rz, ux, uy, uz, fov, aspect = get()
	if type(x) ~= "number" or type(aspect) ~= "number" then return false end
	camX, camY, camZ = x, y, z
	fX, fY, fZ = fx, fy, fz
	rX, rY, rZ = -rx, -ry, -rz
	uX, uY, uZ = ux, uy, uz
	C.fov, C.aspect = fov, aspect
	return true
end

function AVR:UsingCamInfo()
	return self.settings.camInfo ~= false and type(CamInfo) == "table" and type(CamInfo.Get) == "function"
end

function AVR:UpdateCamera()
	C.ok = false
	if not self:HasPositions() then C.err = "no UnitPosition (needs SuperWoW or ClassicAPI)" return false end
	local px, py, pz, map = self:UnitPos("player")
	if not px or not py or not pz then C.err = "no player position" return false end
	if not map then map = self:CurrentMap() end
	local facing, src = self:GetFacing()
	if not facing then C.err = "no player facing" return false end

	local left, right = WorldFrame:GetLeft(), WorldFrame:GetRight()
	local bottom, top = WorldFrame:GetBottom(), WorldFrame:GetTop()
	if not left or not right or not bottom or not top then C.err = "no viewport" return false end
	scrW, scrH = right - left, top - bottom
	if scrW <= 0 or scrH <= 0 then C.err = "no viewport" return false end
	halfW, halfH = scrW * 0.5, scrH * 0.5

	local dist, pitchDeg, yawDeg
	if self:UsingCamInfo() and CamInfoBasis() then
		C.source = "CamInfo"
		-- For the status line: the same numbers a saved view would give.
		local dx, dy, dz = camX - px, camY - py, camZ - pz
		dist = sqrt(dx * dx + dy * dy + dz * dz)
		pitchDeg = math.asin(math.max(-1, math.min(1, -fZ))) * 180 / PI
		yawDeg = math.mod((math.atan2(fY, fX) - facing) * 180 / PI + 720, 360)
		if self.settings.fov then
			pScale = halfH / tan(self.settings.fov * PI / 360)
		else
			pScale = halfH / TanHalfV(C.fov, scrW / scrH)
		end
	else
		C.source = "view"
		dist, pitchDeg, yawDeg = self:ReadView()
		if not dist then C.err = "camera cvars unavailable" return false end
		local s = self.settings
		local pitch = pitchDeg * PI / 180 * (s.pitchSign or 1)
		local yaw = facing + yawDeg * PI / 180 * (s.yawSign or 1)
		local h = self:PivotHeight()
		local side, up, tilt = self:UnitXPCamera()
		pScale = halfH / tan(self:VerticalFov(scrW / scrH) * 0.5)
		Basis(px, py, pz + h, dist, pitch, yaw, side, up, tilt)
	end

	C.px, C.py, C.pz, C.facing, C.map = px, py, pz, facing, map
	C.x, C.y, C.z = camX, camY, camZ
	C.dist, C.pitch, C.yaw = dist, pitchDeg, yawDeg
	C.w, C.h, C.left, C.bottom = scrW, scrH, left, bottom
	C.facingSource = src
	C.err = nil
	C.idle = nil
	C.ok = true
	return true
end

-- Camera state for a one-off action (pinning, starting a tool) at a moment
-- when the per-frame update may have been skipped.
function AVR:EnsureCamera()
	if C.ok then return true end
	if not self.db or not self.settings.enabled then
		C.err = "drawing is disabled"
		return false
	end
	return self:UpdateCamera()
end

-- World position under a screen point (canvas units), on the horizontal
-- plane at height z. nil when the ray does not hit the plane ahead.
function AVR:ScreenToWorld(sx, sy, z)
	if not C.ok then return nil end
	local xn, yn = (sx - halfW) / pScale, (sy - halfH) / pScale
	local dx = fX + rX * xn + uX * yn
	local dy = fY + rY * xn + uY * yn
	local dz = fZ + rZ * xn + uZ * yn
	if dz > -0.001 then return nil end
	local t = (z - camZ) / dz
	if t <= 0 or t > 500 then return nil end
	return camX + dx * t, camY + dy * t, z
end

-- Screen position (canvas units, from the bottom left) of a world point,
-- or nil when it is behind the camera.
function AVR:WorldToScreen(x, y, z)
	if not C.ok then return nil end
	local dx, dy, dz = x - camX, y - camY, z - camZ
	local zc = dx * fX + dy * fY + dz * fZ
	if zc < NEAR then return nil end
	return halfW + (dx * rX + dy * rY + dz * rZ) / zc * pScale,
		halfH + (dx * uX + dy * uY + dz * uZ) / zc * pScale
end

-- World traces through avr.dll 2.2+ (terrain and buildings, WMO instances
-- included). Without it: HasTrace is false and Ground returns nil.
function AVR:HasTrace()
	return type(CamInfo) == "table" and type(CamInfo.Ground) == "function" and type(CamInfo.Trace) == "function"
end

-- Height of the first surface straight down from zTop to zBottom, or nil.
function AVR:Ground(x, y, zTop, zBottom)
	if not self:HasTrace() then return nil end
	return CamInfo.Ground(x, y, zTop, zBottom)
end

-- First surface on a segment: x, y, z, fraction; nil when nothing is hit.
function AVR:Trace(x1, y1, z1, x2, y2, z2)
	if not self:HasTrace() then return nil end
	return CamInfo.Trace(x1, y1, z1, x2, y2, z2)
end

-- World position under the mouse cursor: the ground or building it points at
-- (avr.dll 2.2+), else the point on the plane at height z.
function AVR:CursorToWorld(z, flatOnly)
	if not C.ok then return nil end
	-- GetCursorPosition is unscaled; the canvas works in its own units
	local scale = self.canvas:GetEffectiveScale()
	local mx, my = GetCursorPosition()
	local sx, sy = mx / scale - C.left, my / scale - C.bottom
	if not flatOnly and self:HasTrace() then
		local xn, yn = (sx - halfW) / pScale, (sy - halfH) / pScale
		local dx = fX + rX * xn + uX * yn
		local dy = fY + rY * xn + uY * yn
		local dz = fZ + rZ * xn + uZ * yn
		local n = sqrt(dx * dx + dy * dy + dz * dz)
		local k = 140 / n
		local hx, hy, hz = CamInfo.Trace(camX, camY, camZ, camX + dx * k, camY + dy * k, camZ + dz * k)
		if hx then return hx, hy, hz end
	end
	return self:ScreenToWorld(sx, sy, z or C.pz)
end

-------------------------------------------------------------------------------
-- Renderer
-------------------------------------------------------------------------------

local canvas = CreateFrame("Frame", "AVRCanvas", WorldFrame)
canvas:SetAllPoints(WorldFrame)
canvas:SetFrameStrata("BACKGROUND")
AVR.canvas = canvas

local lines, tris, icons = {}, {}, {}
local nLines, nTris, nIcons = 0, 0, 0
local shownLines, shownTris, shownIcons = 0, 0, 0

local colR, colG, colB, colA = 1, 1, 1, 1
local fillA = 0.3
local lineW = 3

function AVR:SetColor(r, g, b, a)
	colR, colG, colB, colA = r or 1, g or 1, b or 1, a or 1
	fillA = colA * (self.settings.fillAlpha or 0.3)
end

function AVR:SetLineWidth(w)
	w = tonumber(w) or self.settings.lineWidth or 3
	if w < 0.5 then w = 0.5 elseif w > MAX_WIDTH then w = MAX_WIDTH end
	lineW = w
end

local function Segments(segs, default)
	segs = floor(tonumber(segs) or default)
	if segs > MAX_SEGS then return MAX_SEGS end
	return segs
end

-- Liang-Barsky step.
local function ClipT(p, q, t0, t1)
	if p == 0 then
		if q < 0 then return nil end
		return t0, t1
	end
	local r = q / p
	if p < 0 then
		if r > t1 then return nil end
		if r > t0 then t0 = r end
	else
		if r < t0 then return nil end
		if r < t1 then t1 = r end
	end
	return t0, t1
end

-- A line between two screen points: one texture over the segment's bounding
-- box, with texture coordinates skewed so the band in line.tga lies along it.
local function Line2D(x1, y1, x2, y2)
	-- clip to the screen (plus a margin) so the texture stays bounded
	local dx, dy = x2 - x1, y2 - y1
	local t0, t1 = ClipT(-dx, x1 + 20, 0, 1)
	if not t0 then return end
	t0, t1 = ClipT(dx, scrW + 20 - x1, t0, t1)
	if not t0 then return end
	t0, t1 = ClipT(-dy, y1 + 20, t0, t1)
	if not t0 then return end
	t0, t1 = ClipT(dy, scrH + 20 - y1, t0, t1)
	if not t0 then return end
	if t1 < 1 then x2, y2 = x1 + dx * t1, y1 + dy * t1 end
	if t0 > 0 then x1, y1 = x1 + dx * t0, y1 + dy * t0 end
	dx, dy = x2 - x1, y2 - y1

	local len2 = dx * dx + dy * dy
	if len2 < 0.25 then return end
	local len = sqrt(len2)
	local w = lineW
	local hx, hy = abs(dx) * 0.5 + w, abs(dy) * 0.5 + w

	nLines = nLines + 1
	local t = lines[nLines]
	if not t then
		t = canvas:CreateTexture(nil, "ARTWORK")
		t:SetTexture(LINE_TEX)
		lines[nLines] = t
	end
	t:SetPoint("BOTTOMLEFT", canvas, "BOTTOMLEFT", (x1 + x2) * 0.5 - hx, (y1 + y2) * 0.5 - hy)
	t:SetWidth(hx * 2)
	t:SetHeight(hy * 2)

	-- u runs along the line (30 of 32 texels are opaque), v across it (the
	-- band is 12 of 32 texels wide).
	local ku = 0.9375 / len2
	local kv = 0.375 / (w * len)
	local ax, ay = dx * ku * hx, dy * ku * hy
	local bx, by = -dy * kv * hx, dx * kv * hy
	t:SetTexCoord(
		0.5 - ax + ay, 0.5 - bx + by, -- upper left
		0.5 - ax - ay, 0.5 - bx - by, -- lower left
		0.5 + ax + ay, 0.5 + bx + by, -- upper right
		0.5 + ax - ay, 0.5 + bx - by) -- lower right
	t:SetVertexColor(colR, colG, colB, colA)
	t:Show()
end

-- A filled triangle between three screen points: tri.tga holds a right
-- triangle, and any triangle is an affine image of it.
local TRI_M, TRI_S = 3 / 64, 58 / 64
local function Tri2D(ax, ay, bx, by, cx, cy)
	local minx, maxx, miny, maxy = ax, ax, ay, ay
	if bx < minx then minx = bx elseif bx > maxx then maxx = bx end
	if cx < minx then minx = cx elseif cx > maxx then maxx = cx end
	if by < miny then miny = by elseif by > maxy then maxy = by end
	if cy < miny then miny = cy elseif cy > maxy then maxy = cy end
	minx, maxx, miny, maxy = minx - 1, maxx + 1, miny - 1, maxy + 1
	if minx < 0 then minx = 0 end
	if miny < 0 then miny = 0 end
	if maxx > scrW then maxx = scrW end
	if maxy > scrH then maxy = scrH end
	if maxx <= minx or maxy <= miny then return end

	local e1x, e1y, e2x, e2y = bx - ax, by - ay, cx - ax, cy - ay
	local det = e1x * e2y - e1y * e2x
	if abs(det) < 0.5 then return end
	-- texture coordinates as a function of screen position p:
	--   tu = M + S * ( e2y*(px-ax) - e2x*(py-ay)) / det
	--   tv = M + S * (-e1y*(px-ax) + e1x*(py-ay)) / det
	local k = TRI_S / det
	local ux, uy, vx, vy = e2y * k, -e2x * k, -e1y * k, e1x * k
	local x0, x1, y0, y1 = minx - ax, maxx - ax, miny - ay, maxy - ay

	nTris = nTris + 1
	local t = tris[nTris]
	if not t then
		t = canvas:CreateTexture(nil, "BORDER")
		t:SetTexture(TRI_TEX)
		tris[nTris] = t
	end
	t:SetPoint("BOTTOMLEFT", canvas, "BOTTOMLEFT", minx, miny)
	t:SetWidth(maxx - minx)
	t:SetHeight(maxy - miny)
	t:SetTexCoord(
		TRI_M + ux * x0 + uy * y1, TRI_M + vx * x0 + vy * y1, -- upper left
		TRI_M + ux * x0 + uy * y0, TRI_M + vx * x0 + vy * y0, -- lower left
		TRI_M + ux * x1 + uy * y1, TRI_M + vx * x1 + vy * y1, -- upper right
		TRI_M + ux * x1 + uy * y0, TRI_M + vx * x1 + vy * y0) -- lower right
	t:SetVertexColor(colR, colG, colB, fillA)
	t:Show()
end

-- Ground decals (avr.dll): while a frame is built for them, shapes go to
-- the DLL as map triangles instead of screen textures. See AVR:OnFrame.
local decalMode = false -- shapes go to the DLL
local draw2D = true      -- shapes are also drawn as the 2D overlay
local DecalLine, DecalTri
local DECAL_WIDTH = 0.1 -- yards per unit of line width

-- A line between two world points, in the current colour and width.
local function Line3D(x1, y1, z1, x2, y2, z2)
	if decalMode then
		DecalLine(x1, y1, z1, x2, y2, z2, lineW * DECAL_WIDTH, colR, colG, colB, colA)
	end
	if not draw2D then return end
	local dx, dy, dz = x1 - camX, y1 - camY, z1 - camZ
	local za = dx * fX + dy * fY + dz * fZ
	local xa = dx * rX + dy * rY + dz * rZ
	local ya = dx * uX + dy * uY + dz * uZ
	dx, dy, dz = x2 - camX, y2 - camY, z2 - camZ
	local zb = dx * fX + dy * fY + dz * fZ
	local xb = dx * rX + dy * rY + dz * rZ
	local yb = dx * uX + dy * uY + dz * uZ

	if za < NEAR then
		if zb < NEAR then return end
		local t = (NEAR - za) / (zb - za)
		xa, ya, za = xa + (xb - xa) * t, ya + (yb - ya) * t, NEAR
	elseif zb < NEAR then
		local t = (NEAR - zb) / (za - zb)
		xb, yb, zb = xb + (xa - xb) * t, yb + (ya - yb) * t, NEAR
	end
	Line2D(halfW + xa / za * pScale, halfH + ya / za * pScale,
		halfW + xb / zb * pScale, halfH + yb / zb * pScale)
end

-- A filled triangle between three world points, in the current colour.
local tvx, tvy, tvz = {}, {}, {}
local osx, osy = {}, {}
local function Tri3D(x1, y1, z1, x2, y2, z2, x3, y3, z3)
	if decalMode then
		DecalTri(x1, y1, z1, x2, y2, z2, x3, y3, z3, colR, colG, colB, fillA)
	end
	if not draw2D then return end
	local dx, dy, dz = x1 - camX, y1 - camY, z1 - camZ
	tvz[1] = dx * fX + dy * fY + dz * fZ
	tvx[1] = dx * rX + dy * rY + dz * rZ
	tvy[1] = dx * uX + dy * uY + dz * uZ
	dx, dy, dz = x2 - camX, y2 - camY, z2 - camZ
	tvz[2] = dx * fX + dy * fY + dz * fZ
	tvx[2] = dx * rX + dy * rY + dz * rZ
	tvy[2] = dx * uX + dy * uY + dz * uZ
	dx, dy, dz = x3 - camX, y3 - camY, z3 - camZ
	tvz[3] = dx * fX + dy * fY + dz * fZ
	tvx[3] = dx * rX + dy * rY + dz * rZ
	tvy[3] = dx * uX + dy * uY + dz * uZ

	-- clip against the near plane; leaves 0, 3 or 4 vertices
	local n = 0
	for i = 1, 3 do
		local j = i + 1
		if j > 3 then j = 1 end
		local zi, zj = tvz[i], tvz[j]
		local inI, inJ = zi >= NEAR, zj >= NEAR
		if inI then
			n = n + 1
			osx[n] = halfW + tvx[i] / zi * pScale
			osy[n] = halfH + tvy[i] / zi * pScale
		end
		if inI ~= inJ then
			local t = (NEAR - zi) / (zj - zi)
			n = n + 1
			osx[n] = halfW + (tvx[i] + (tvx[j] - tvx[i]) * t) / NEAR * pScale
			osy[n] = halfH + (tvy[i] + (tvy[j] - tvy[i]) * t) / NEAR * pScale
		end
	end
	if n < 3 then return end
	Tri2D(osx[1], osy[1], osx[2], osy[2], osx[3], osy[3])
	if n == 4 then Tri2D(osx[1], osy[1], osx[3], osy[3], osx[4], osy[4]) end
end

function AVR:Line3D(x1, y1, z1, x2, y2, z2) Line3D(x1, y1, z1, x2, y2, z2) end

-- A screen-facing picture at a world point, 'size' yards across (kept
-- between 12 and 96 screen units). Always drawn on top, in every mode.
function AVR:Icon(x, y, z, size, texture, l, r, t, b, cr, cg, cb, ca)
	local dx, dy, dz = x - camX, y - camY, z - camZ
	local zc = dx * fX + dy * fY + dz * fZ
	if zc < NEAR then return end
	local sx = halfW + (dx * rX + dy * rY + dz * rZ) / zc * pScale
	local sy = halfH + (dx * uX + dy * uY + dz * uZ) / zc * pScale
	local px = size * pScale / zc
	if px < 12 then px = 12 elseif px > 96 then px = 96 end
	if sx < -px or sy < -px or sx > scrW + px or sy > scrH + px then return end
	nIcons = nIcons + 1
	local tex = icons[nIcons]
	if not tex then
		tex = canvas:CreateTexture(nil, "OVERLAY")
		icons[nIcons] = tex
	end
	tex:SetTexture(texture)
	tex:SetTexCoord(l or 0, r or 1, t or 0, b or 1)
	tex:SetVertexColor(cr or 1, cg or 1, cb or 1, ca or 1)
	tex:ClearAllPoints()
	tex:SetPoint("CENTER", canvas, "BOTTOMLEFT", sx, sy)
	tex:SetWidth(px)
	tex:SetHeight(px)
	tex:Show()
end
function AVR:Tri3D(x1, y1, z1, x2, y2, z2, x3, y3, z3) Tri3D(x1, y1, z1, x2, y2, z2, x3, y3, z3) end

-- Roughly: could anything within 'radius' of this point be in front of the
-- camera and inside the draw distance?
function AVR:InRange(x, y, z, radius)
	local dx, dy, dz = x - camX, y - camY, z - camZ
	local lim = (self.settings.maxDistance or 200) + (radius or 0)
	if dx * dx + dy * dy + dz * dz > lim * lim then return false end
	return dx * fX + dy * fY + dz * fZ > -(radius or 0)
end

-- A flat circle. 'segs' defaults by radius.
function AVR:Circle(x, y, z, radius, segs, filled)
	if not self:InRange(x, y, z, radius) then return end
	segs = Segments(segs, 0)
	if segs < 3 then
		segs = 24
		if radius > 12 then segs = 36 end
		if radius > 30 then segs = 48 end
		if radius < 2 then segs = 12 end
	end
	local step = 2 * PI / segs
	local lx, ly = x + radius, y
	for i = 1, segs do
		local a = i * step
		local nx, ny = x + radius * cos(a), y + radius * sin(a)
		Line3D(lx, ly, z, nx, ny, z)
		if filled then Tri3D(x, y, z, lx, ly, z, nx, ny, z) end
		lx, ly = nx, ny
	end
end

-- A circular sector from angle a0 to a1 (radians, counter-clockwise from
-- north), with its two edges.
function AVR:Sector(x, y, z, radius, a0, a1, segs, filled)
	if not self:InRange(x, y, z, radius) then return end
	local span = a1 - a0
	-- past a full turn a cone is just a circle
	if span > 2 * PI then span = 2 * PI elseif span < -2 * PI then span = -2 * PI end
	segs = Segments(segs, 0)
	if segs < 1 then
		segs = Segments(abs(span) / (2 * PI) * 36 + 0.5, 0)
		if segs < 2 then segs = 2 end
	end
	local step = span / segs
	local lx, ly = x + radius * cos(a0), y + radius * sin(a0)
	Line3D(x, y, z, lx, ly, z)
	for i = 1, segs do
		local a = a0 + i * step
		local nx, ny = x + radius * cos(a), y + radius * sin(a)
		Line3D(lx, ly, z, nx, ny, z)
		if filled then Tri3D(x, y, z, lx, ly, z, nx, ny, z) end
		lx, ly = nx, ny
	end
	Line3D(lx, ly, z, x, y, z)
end

-- A ring sector between radii r0 and r1 (r0 = 0: an ordinary sector) from
-- angle a0 to a1; a0 == a1 - 2pi gives a full ring (donut).
function AVR:RingSector(x, y, z, r0, r1, a0, a1, segs, filled)
	if not self:InRange(x, y, z, r1) then return end
	if r0 <= 0 then return self:Sector(x, y, z, r1, a0, a1, segs, filled) end
	local span = a1 - a0
	if span > 2 * PI then span = 2 * PI elseif span < -2 * PI then span = -2 * PI end
	local full = abs(span) > 2 * PI - 0.001
	segs = Segments(segs, 0)
	if segs < 1 then
		segs = Segments(abs(span) / (2 * PI) * 48 + 0.5, 0)
		if segs < 2 then segs = 2 end
	end
	local step = span / segs
	local c, sn = cos(a0), sin(a0)
	local ix, iy, ox, oy = x + r0 * c, y + r0 * sn, x + r1 * c, y + r1 * sn
	if not full then Line3D(ix, iy, z, ox, oy, z) end
	for i = 1, segs do
		local a = a0 + i * step
		c, sn = cos(a), sin(a)
		local nix, niy, nox, noy = x + r0 * c, y + r0 * sn, x + r1 * c, y + r1 * sn
		Line3D(ix, iy, z, nix, niy, z)
		Line3D(ox, oy, z, nox, noy, z)
		if filled then
			Tri3D(ix, iy, z, ox, oy, z, nox, noy, z)
			Tri3D(ix, iy, z, nox, noy, z, nix, niy, z)
		end
		ix, iy, ox, oy = nix, niy, nox, noy
	end
	if not full then Line3D(ix, iy, z, ox, oy, z) end
end

-------------------------------------------------------------------------------
-- Drawing meshes
-------------------------------------------------------------------------------

function AVR:UnitFacing(unit)
	if UnitIsUnit(unit, "player") then return C.facing end
	if UnitFacing then
		local ok, f = pcall(UnitFacing, unit)
		if ok and type(f) == "number" then return f end
	end
	return nil
end

-- The first anchor: x, y, z, facing (nil when it cannot be placed).
local function Anchor1(self, m)
	if m.unit then
		local u = self:ResolveUnit(m.unit)
		if not u then return nil end
		local x, y, z = self:UnitPos(u)
		if not x or not y then return nil end
		local def = self.types[m.type]
		local follow = m.followRotation or (def and def.alwaysFollow)
		return x, y, z or C.pz, follow and self:UnitFacing(u) or (m.rot or 0)
	end
	if not m.x or not m.y or not m.z then return nil end
	-- pinned on another continent or in another instance
	if m.map and C.map and m.map ~= C.map then return nil end
	return m.x, m.y, m.z, m.rot or 0
end

-- The second anchor (unit2 / name, or a pinned x2, y2, z2): x, y, z or nil.
function AVR:Anchor2(m)
	if m.unit2 and m.unit2 ~= "" then
		local u = self:ResolveUnit(m.unit2)
		if not u then return nil end
		local x, y, z = self:UnitPos(u)
		if not x or not y then return nil end
		return x, y, z or C.pz
	end
	if m.x2 and m.y2 then
		if m.map and C.map and m.map ~= C.map then return nil end
		return m.x2, m.y2, m.z2 or m.z or C.pz
	end
	return nil
end

--[[ Where a mesh is right now: x, y, z, facing, and the second anchor
	(x2, y2, z2) when it has one. nil when it cannot be placed.

	With a second anchor the facing is the direction from the first to the
	second (the units' own facing is ignored) and 'center' puts the shape
	half way between them. When the second anchor cannot be found, the mesh
	behaves as if it had none. ox / oy move it forward / right along the
	facing, oz up.
]]
function AVR:Locate(m)
	local x, y, z, f = Anchor1(self, m)
	if not x then return nil end
	local x2, y2, z2 = self:Anchor2(m)
	if x2 then
		local def = self.types[m.type]
		local dx, dy = x2 - x, y2 - y
		-- shapes that always follow facing keep it; the second anchor only
		-- serves 'center' for them
		if dx * dx + dy * dy > 0.0001 and not (def and def.alwaysFollow) then f = math.atan2(dy, dx) end
		if m.center then
			x, y, z = (x + x2) * 0.5, (y + y2) * 0.5, (z + z2) * 0.5
		end
	end
	local ox, oy = m.ox or 0, m.oy or 0
	if ox ~= 0 or oy ~= 0 then
		local cf, sf = cos(f), sin(f)
		x = x + cf * ox + sf * oy -- forward, then right
		y = y + sf * ox - cf * oy
	end
	local oz = m.oz or 0
	return x, y, z + oz, f, x2, y2, x2 and (z2 + oz)
end

-- Turns a unit-anchored mesh into one fixed to the ground where it is now
-- (both anchors, when it has two).
function AVR:PinMesh(m)
	self:EnsureCamera() -- for the player's height and current map
	local x, y, z, f = Anchor1(self, m)
	if not x then return false end
	local x2, y2, z2 = self:Anchor2(m)
	if m.unit and not x2 then
		-- one anchor: keep the offsets' result, as before
		local lx, ly, lz, lf = self:Locate(m)
		x, y, z, f = lx, ly, lz - (m.oz or 0), lf
		m.ox, m.oy = nil, nil
	end
	m.x, m.y, m.z, m.rot, m.map = x, y, z, f, C.map
	if x2 then m.x2, m.y2, m.z2 = x2, y2, z2 end
	m.unit, m.unit2, m.followRotation = nil, nil, nil
	return true
end

function AVR:DrawMesh(m)
	if m.hidden then return end
	local def = self.types[m.type]
	if not def then return end
	self:SetColor(m.r, m.g, m.b, m.a)
	self:SetLineWidth(m.width)
	if def.absolute then
		if m.map and C.map and m.map ~= C.map then return end
		def.Draw(m)
		return
	end
	local x, y, z, f, x2, y2, z2 = self:Locate(m)
	if not x then return end
	def.Draw(m, x, y, z, f, x2, y2, z2)
end

local function HideUnused()
	for i = nLines + 1, shownLines do lines[i]:Hide() end
	for i = nTris + 1, shownTris do tris[i]:Hide() end
	for i = nIcons + 1, shownIcons do icons[i]:Hide() end
	shownLines, shownTris, shownIcons = nLines, nTris, nIcons
end

-- Anything to draw this frame? With nothing, the camera is left alone: no
-- SaveView every frame for an addon that is showing nothing.
function AVR:HasWork()
	if self.ActiveTool and self:ActiveTool() then return true end
	if getn(self.temps) > 0 then return true end
	if self.HasMarkers and self:HasMarkers() then return true end
	for _, scene in ipairs(self.db.scenes) do
		if scene.visible then
			for _, m in ipairs(scene.meshes) do
				if not m.hidden then return true end
			end
		end
	end
	return false
end

--[[ Drawing modes. With avr.dll, three can be switched on and off:
	- ground projection (settings.ground, on by default): the DLL redraws
	  terrain and buildings with the shapes on them;
	- screen space (settings.screen, off by default): one full-screen pass that
	  puts them on everything, props too, but needs Multisampling at 1x; while
	  it runs, ground projection stands down;
	- the mesh (settings.mesh): "2d" draws the shapes on top of the picture as
	  before, "3d" has the DLL draw them flat at their own height, hidden by
	  what is in front, "off" not at all. "auto" (the default) is 2D only when
	  neither projection is on.
	The DLL reports on the previous frame: when it had shapes but drew nothing
	(no device hook, an unknown renderer), AVR goes back to the 2D mesh after
	half a second and says why once.
]]
local DECAL_HALF = 128 -- yards from the player covered by the decal texture
local decalMisses = 0
local dllSent = {}

function AVR:HasDLL()
	local d = AVRDecals
	return type(d) == "table" and type(d.Begin) == "function" and type(d.Line3) == "function"
end

-- What draws this frame: projections on, mesh mode ("2d", "3d", "off"), and
-- whether the DLL gets the shapes.
function AVR:DrawModes()
	local s = self.settings
	local dll = self:HasDLL() and not self.decalFailed
	local ground = dll and s.ground ~= false
	local screen = dll and s.screen == true
	local mesh = s.mesh or "auto"
	if mesh == "auto" then mesh = (ground or screen) and "off" or "2d" end
	if mesh == "3d" and not dll then mesh = "2d" end
	if self.decalFailed and mesh == "off" then mesh = "2d" end
	return ground, screen, mesh, dll and (ground or screen or mesh == "3d")
end

-- Kept for /avr status and other callers.
function AVR:UsingDecals()
	local ground, screen = self:DrawModes()
	return ground or screen
end

local function SendToggle(name, on)
	local v = on and 1 or 0
	if dllSent[name] ~= v then
		AVRDecals.Set(name, v)
		dllSent[name] = v
	end
end

function AVR:CheckDecals()
	local _, _, tris, active, note = AVRDecals.Status()
	if tris and tris > 0 and not active then
		decalMisses = decalMisses + 1
		if decalMisses > 30 then
			self.decalFailed = true
			AVRDecals.Clear()
			self:Print("avr.dll drew nothing (" .. tostring(note) .. "); drawing on top of the world instead. /avr ground, /avr screen or /avr mesh tries again.")
		end
	else
		decalMisses = 0
	end
end

function AVR:OnFrame()
	nLines, nTris, nIcons = 0, 0, 0
	decalMode = false
	local work = self.db and self.settings.enabled and self:HasWork()
	if not work then
		C.ok, C.err, C.idle = false, nil, true
	end
	local ground, screen, mesh, decals = self:DrawModes()
	if decals then
		self:CheckDecals()
		ground, screen, mesh, decals = self:DrawModes()
	end
	if self:HasDLL() then
		dllSent = AVRDecals.dllSent == dllSent and dllSent or {} -- a /reload of the DLL's table resends
		AVRDecals.dllSent = dllSent
		SendToggle("ground", ground)
		SendToggle("screen", screen)
		SendToggle("mesh3d", mesh == "3d")
	end
	draw2D = mesh == "2d"
	if self.decalsShown and (not decals or not work) then
		AVRDecals.Clear()
		self.decalsShown = nil
	end
	if work and self:UpdateCamera() then
		if decals then
			local d = AVRDecals
			DecalLine, DecalTri = d.Line3, d.Tri3
			d.Begin(C.px, C.py, DECAL_HALF, C.pz, self.settings.decalBand or 25)
			decalMode = true
		end
		for _, scene in ipairs(self.db.scenes) do
			if scene.visible then
				for _, m in ipairs(scene.meshes) do self:DrawMesh(m) end
			end
		end
		local temps = self.temps
		local now = GetTime()
		for i = getn(temps), 1, -1 do
			local m = temps[i]
			if m.expires and m.expires < now then
				tremove(temps, i)
			else
				self:DrawMesh(m)
			end
		end
		if self.DrawMarkers then self:DrawMarkers() end
		if self.DrawTool then self:DrawTool() end
		if decalMode then
			decalMode = false
			AVRDecals.End()
			self.decalsShown = true
		end
	end
	HideUnused()
end

--[[ When to draw. OnUpdate scripts run before the game updates its camera
	for the frame, so drawing there uses the previous frame's camera, and
	drawings trail the view by a frame while it turns. avr.dll calls
	CamInfo.OnFrame right after the camera update: AVR draws from there when
	it can, and from OnUpdate otherwise. The CamInfo table comes back empty
	after a /reload (and may appear after AVR loads), so the hook is checked
	every frame. Another addon's OnFrame is kept and called first.
]]
local function OnCameraFrame()
	local prev = AVR.camInfoPrev
	if prev then prev() end
	if AVR.db and AVR:UsingCamInfo() then
		AVR.camInfoSeen = true
		AVR:OnFrame()
	end
end

canvas:SetScript("OnUpdate", function()
	local ci = CamInfo
	if type(ci) == "table" and type(ci.Frame) == "function" and ci.OnFrame ~= OnCameraFrame then
		AVR.camInfoPrev = ci.OnFrame
		ci.OnFrame = OnCameraFrame
	end
	-- The callback drew since the last OnUpdate: leave it to the callback.
	if AVR.camInfoSeen then
		AVR.camInfoSeen = false
	else
		AVR:OnFrame()
	end
end)

-------------------------------------------------------------------------------
-- Public API for other addons (boss mods and the like)
-------------------------------------------------------------------------------

-- Circle around a unit for 'duration' seconds. Returns the mesh.
function AVR:MarkUnit(unit, radius, duration, r, g, b, a, filled)
	return self:AddTemp("circle", {
		unit = unit, radius = radius or 5, filled = filled,
		r = r or 1, g = g or 0, b = b or 0, a = a or 0.9,
	}, duration)
end

-- Circle fixed at a world position (default: where the unit stands now).
function AVR:MarkPosition(x, y, z, radius, duration, r, g, b, a, filled)
	self:EnsureCamera() -- for the player's height and current map
	if type(x) == "string" then
		local u = self:ResolveUnit(x)
		if not u then return nil end
		x, y, z = self:UnitPos(u)
		if not x then return nil end
	end
	return self:AddTemp("circle", {
		x = x, y = y, z = z or C.pz, map = C.map, radius = radius or 5, filled = filled,
		r = r or 1, g = g or 0, b = b or 0, a = a or 0.9,
	}, duration)
end

-- Range check circle around the player that turns red when a group member
-- stands inside it.
function AVR:RangeWarning(radius, duration)
	return self:AddTemp("range", { unit = "player", radius = radius or 10 }, duration)
end

-------------------------------------------------------------------------------
-- Events
-------------------------------------------------------------------------------

local events = CreateFrame("Frame")
events:RegisterEvent("VARIABLES_LOADED")
events:RegisterEvent("RAID_ROSTER_UPDATE")
events:RegisterEvent("PARTY_MEMBERS_CHANGED")
events:RegisterEvent("CHAT_MSG_ADDON")
events:RegisterEvent("UNIT_MODEL_CHANGED")
events:RegisterEvent("PLAYER_ENTERING_WORLD")
events:SetScript("OnEvent", function()
	if event == "VARIABLES_LOADED" then
		AVR:InitDB()
		if not AVR:HasPositions() then
			AVR:Print("No UnitPosition (SuperWoW or ClassicAPI) - nothing can be drawn.")
		end
	elseif event == "UNIT_MODEL_CHANGED" then
		if arg1 == "player" then AVR:ResetPivotProbe() end
	elseif event == "PLAYER_ENTERING_WORLD" then
		AVR:ResetPivotProbe()
		groupDirty = true
		if AVR.OnRosterChanged then AVR:OnRosterChanged() end
	elseif event == "CHAT_MSG_ADDON" then
		if AVR.OnAddonMessage then AVR:OnAddonMessage(arg1, arg2, arg3, arg4) end
	else
		groupDirty = true
		if AVR.OnRosterChanged then AVR:OnRosterChanged() end
	end
end)
