--[[ AVR raid markers: the eight raid target symbols dropped on the ground,
	like the world markers of later expansions.

	Each is a filled circle in the symbol's colour on the ground (drawn like
	any other shape, so ground projection and the 3D mesh apply) with the
	symbol floating above it. In a raid only the leader and assists can
	place them; in a party anyone; alone they are yours only. Markers placed
	by the leader or an assist reach everyone with AVR, whatever their
	setting for shared drawings. They are kept across /reload.
]]

local AVR = AVR
local floor = math.floor

local ICON_TEX = "Interface\\TargetingFrame\\UI-RaidTargetingIcons"
local RADIUS = 1.4

AVR.markerInfo = {
	{ name = "Star", r = 1, g = 0.92, b = 0.2 },
	{ name = "Circle", r = 1, g = 0.5, b = 0.1 },
	{ name = "Diamond", r = 0.85, g = 0.3, b = 1 },
	{ name = "Triangle", r = 0.2, g = 1, b = 0.2 },
	{ name = "Moon", r = 0.75, g = 0.85, b = 1 },
	{ name = "Square", r = 0.2, g = 0.55, b = 1 },
	{ name = "Cross", r = 1, g = 0.2, b = 0.2 },
	{ name = "Skull", r = 1, g = 1, b = 1 },
}
AVR.markerTexture = ICON_TEX

function AVR:MarkerTexCoord(i)
	local col, row = math.mod(i - 1, 4), floor((i - 1) / 4)
	return col * 0.25, col * 0.25 + 0.25, row * 0.25, row * 0.25 + 0.25
end

-- Marker number from 1..8 or a symbol name ("skull", "x" for cross).
function AVR:MarkerIndex(v)
	local n = tonumber(v)
	if n and n >= 1 and n <= 8 then return floor(n) end
	if type(v) ~= "string" then return nil end
	v = string.lower(v)
	if v == "x" then return 7 end
	for i, info in ipairs(self.markerInfo) do
		if string.lower(info.name) == v then return i end
	end
	return nil
end

local function Markers(self)
	if type(self.db.markers) ~= "table" then self.db.markers = {} end
	return self.db.markers
end

function AVR:HasMarkers()
	if not self.db or not self.db.markers then return false end
	for i = 1, 8 do
		if self.db.markers[i] then return true end
	end
	return false
end

-- Stores a marker (no message).
function AVR:SetMarker(i, x, y, z, map)
	Markers(self)[i] = { x = x, y = y, z = z, map = map }
	if self.RefreshGUI then self:RefreshGUI() end
end

function AVR:ClearMarkerLocal(i)
	local t = Markers(self)
	if i then
		t[i] = nil
	else
		for k = 1, 8 do t[k] = nil end
	end
	if self.RefreshGUI then self:RefreshGUI() end
end

local function Fmt(v)
	return string.format("%.2f", v)
end

-- Places marker i. 'where': "here" (your feet, the default), "cursor" (the
-- ground under the mouse), or a unit / name, or explicit x, y, z.
function AVR:PlaceMarker(i, where, x, y, z)
	i = self:MarkerIndex(i)
	if not i then
		self:Print("Unknown marker; use 1-8 or star, circle, diamond, triangle, moon, square, cross, skull.")
		return
	end
	if not self:MayMark(UnitName("player")) then
		self:Print("Only the raid leader and assists can place raid markers.")
		return
	end
	self:EnsureCamera()
	if not x then
		where = where or "here"
		if where == "cursor" then
			x, y, z = self:CursorToWorld()
		else
			local u = self:ResolveUnit(where == "here" and "player" or where)
			if u then x, y, z = self:UnitPos(u) end
		end
	end
	if not x then
		self:Print("No position to place the marker at.")
		return
	end
	z = z or self.cam.pz or 0
	local map = self.cam.map or self:CurrentMap()
	self:SetMarker(i, x, y, z, map)
	self:SendControl("M:" .. i .. ":" .. Fmt(x) .. ":" .. Fmt(y) .. ":" .. Fmt(z) .. ":" .. tostring(map or ""))
end

-- Removes marker i, or all of them with i nil.
function AVR:ClearMarker(i)
	if i then
		i = self:MarkerIndex(i)
		if not i then return end
	end
	if self:GroupChannel() and not self:MayMark(UnitName("player")) then
		self:Print("Only the raid leader and assists can clear raid markers.")
		return
	end
	self:ClearMarkerLocal(i)
	self:SendControl("M:" .. (i or 0) .. ":-")
end

-- "M:" already stripped: "<n>:<x>:<y>:<z>:<map>" or "<n>:-".
function AVR:OnMarkerMessage(body, from)
	local _, _, n, rest = string.find(body, "^(%d):(.*)$")
	n = tonumber(n)
	if not n or n > 8 then return end
	if rest == "-" then
		self:ClearMarkerLocal(n > 0 and n or nil)
		return
	end
	if n < 1 then return end
	local _, _, x, y, z, map = string.find(rest, "^(%-?[%d%.]+):(%-?[%d%.]+):(%-?[%d%.]+):(%d*)$")
	x, y, z = tonumber(x), tonumber(y), tonumber(z)
	if not x or not y or not z then return end
	if x ~= x or y ~= y or z ~= z or math.abs(x) > 100000 or math.abs(y) > 100000 or math.abs(z) > 100000 then return end
	self:SetMarker(n, x, y, z, tonumber(map))
end

-- Called by the core every frame, with the camera current.
function AVR:DrawMarkers()
	local t = self.db.markers
	if not t then return end
	local map = self.cam.map
	local icons = self.settings.markerIcons ~= false
	self:SetLineWidth()
	for i = 1, 8 do
		local mk = t[i]
		if mk and not (mk.map and map and mk.map ~= map) and self:InRange(mk.x, mk.y, mk.z, RADIUS) then
			local info = self.markerInfo[i]
			self:SetColor(info.r, info.g, info.b, 0.9)
			self:Circle(mk.x, mk.y, mk.z, RADIUS, 24, true)
			if icons then
				local l, r, tp, b = self:MarkerTexCoord(i)
				self:Icon(mk.x, mk.y, mk.z + 2.2, 1.6, ICON_TEX, l, r, tp, b)
			end
		end
	end
end
