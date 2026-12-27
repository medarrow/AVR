--[[ AVR mesh types.

	Every mesh is a plain table (so it can be saved and shared) with a 'type'
	naming one of the definitions registered here. Anchored types are handed
	the resolved position and facing; 'absolute' types carry world coordinates
	of their own.
]]

local AVR = AVR
local sin, cos, sqrt = math.sin, math.cos, math.sqrt
local PI = math.pi
local getn = table.getn

local function Where(m)
	local w = m.unit and ("@" .. m.unit) or "pinned"
	if m.unit2 and m.unit2 ~= "" then
		w = w .. (m.center and " / " or " > ") .. m.unit2
	elseif m.x2 then
		w = w .. (m.center and " / pinned" or " > pinned")
	end
	return w
end

-- The stretch a line-like shape covers: from the first anchor to the second
-- (or 'len' yards along the facing without one), less 'gap' yards at each
-- anchor. With 'center' and two anchors: 'len' yards centred between them.
-- Returns x1, y1, z1, x2, y2, z2, or nil when the gaps eat it all.
local function Span(m, x, y, z, f, x2, y2, z2, len)
	local gap = m.gap or 0
	local ax, ay, az, bx, by, bz
	if x2 and not m.center then
		ax, ay, az, bx, by, bz = x, y, z, x2, y2, z2
	elseif x2 then
		local h = len * 0.5
		local c, sn = cos(f), sin(f)
		ax, ay, az, bx, by, bz = x - c * h, y - sn * h, z, x + c * h, y + sn * h, z
		gap = 0
	else
		ax, ay, az = x, y, z
		bx, by, bz = x + cos(f) * (len + gap), y + sin(f) * (len + gap), z
	end
	local dx, dy, dz = bx - ax, by - ay, bz - az
	local d = sqrt(dx * dx + dy * dy + dz * dz)
	if d < 0.01 then return nil end
	local g0 = gap
	local g1 = x2 and not m.center and gap or 0
	if g0 + g1 >= d then return nil end
	local k0, k1 = g0 / d, 1 - g1 / d
	return ax + dx * k0, ay + dy * k0, az + dz * k0, ax + dx * k1, ay + dy * k1, az + dz * k1
end

local function Num(v)
	if not v then return "?" end
	if v == math.floor(v) then return string.format("%d", v) end
	return string.format("%.1f", v)
end

-------------------------------------------------------------------------------
-- Circle
-------------------------------------------------------------------------------

AVR:RegisterMeshType("circle", {
	label = "Circle",
	defaults = { radius = 8, unit = "player" },
	fields = {
		{ key = "radius", label = "Radius (yd)", kind = "number" },
		{ key = "filled", label = "Filled", kind = "bool" },
	},
	Draw = function(m, x, y, z)
		AVR:Circle(x, y, z, m.radius or 8, m.segments, m.filled)
	end,
	Summary = function(m) return Num(m.radius) .. " yd " .. Where(m) end,
})

-------------------------------------------------------------------------------
-- Cone
-------------------------------------------------------------------------------

AVR:RegisterMeshType("cone", {
	label = "Cone",
	defaults = { radius = 10, angle = 90, dir = 0, unit = "player", followRotation = true },
	fields = {
		{ key = "radius", label = "Length (yd)", kind = "number" },
		{ key = "angle", label = "Angle (deg)", kind = "number" },
		{ key = "dir", label = "Turn (deg)", kind = "number" },
		{ key = "filled", label = "Filled", kind = "bool" },
	},
	Draw = function(m, x, y, z, f)
		local half = (m.angle or 90) * PI / 360
		local mid = f - (m.dir or 0) * PI / 180 -- positive turn = clockwise
		AVR:Sector(x, y, z, m.radius or 10, mid - half, mid + half, nil, m.filled)
	end,
	Summary = function(m) return Num(m.radius) .. " yd, " .. Num(m.angle) .. " deg " .. Where(m) end,
})

-------------------------------------------------------------------------------
-- Marker: a cross inside a hexagon
-------------------------------------------------------------------------------

local function Hexagon(x, y, z, size)
	AVR:Circle(x, y, z, size, 6, false)
end

AVR:RegisterMeshType("marker", {
	label = "Marker",
	defaults = { size = 1.5 },
	fields = {
		{ key = "size", label = "Size (yd)", kind = "number" },
	},
	Draw = function(m, x, y, z)
		local s = m.size or 1.5
		if not AVR:InRange(x, y, z, s) then return end
		local d = s * 0.6
		AVR:Line3D(x - d, y - d, z, x + d, y + d, z)
		AVR:Line3D(x - d, y + d, z, x + d, y - d, z)
		Hexagon(x, y, z, s)
	end,
	Summary = function(m) return Where(m) end,
})

-------------------------------------------------------------------------------
-- Arrow: from the anchor along its facing
-------------------------------------------------------------------------------

AVR:RegisterMeshType("arrow", {
	label = "Arrow",
	defaults = { length = 10, dir = 0, unit = "player", followRotation = true },
	fields = {
		{ key = "length", label = "Length (yd)", kind = "number" },
		{ key = "dir", label = "Turn (deg)", kind = "number" },
		{ key = "both", label = "Both ends", kind = "bool" },
	},
	Draw = function(m, x, y, z, f, x2, y2, z2)
		local len = m.length or 10
		if not x2 then f = f - (m.dir or 0) * PI / 180 end
		local sx, sy, sz, tx, ty, tz = Span(m, x, y, z, f, x2, y2, z2, len)
		if not sx then return end
		local dx, dy = tx - sx, ty - sy
		len = sqrt(dx * dx + dy * dy)
		if not AVR:InRange(sx, sy, sz, len) and not AVR:InRange(tx, ty, tz, len) then return end
		AVR:Line3D(sx, sy, sz, tx, ty, tz)
		-- head: two barbs swept back 150 degrees either side
		local a = len > 0.01 and math.atan2(dy, dx) or f
		local h = len * 0.2
		if h > 3 then h = 3 end
		local b1, b2 = a + PI * 5 / 6, a - PI * 5 / 6
		AVR:Line3D(tx, ty, tz, tx + cos(b1) * h, ty + sin(b1) * h, tz)
		AVR:Line3D(tx, ty, tz, tx + cos(b2) * h, ty + sin(b2) * h, tz)
		if m.both then
			AVR:Line3D(sx, sy, sz, sx - cos(b1) * h, sy - sin(b1) * h, sz)
			AVR:Line3D(sx, sy, sz, sx - cos(b2) * h, sy - sin(b2) * h, sz)
		end
	end,
	Summary = function(m) return Num(m.length) .. " yd " .. Where(m) end,
})

-------------------------------------------------------------------------------
-- Line / beam: between two anchors, or along the facing; with a width it is
-- a rectangle (a beam to stand in or out of)
-------------------------------------------------------------------------------

AVR:RegisterMeshType("line", {
	label = "Line / beam",
	defaults = { length = 20, beam = 0, unit = "player", followRotation = true },
	fields = {
		{ key = "length", label = "Length (yd)", kind = "number" },
		{ key = "beam", label = "Width (yd)", kind = "number" },
		{ key = "dir", label = "Turn (deg)", kind = "number" },
		{ key = "filled", label = "Filled", kind = "bool" },
	},
	Draw = function(m, x, y, z, f, x2, y2, z2)
		if not x2 then f = f - (m.dir or 0) * PI / 180 end
		local sx, sy, sz, tx, ty, tz = Span(m, x, y, z, f, x2, y2, z2, m.length or 20)
		if not sx then return end
		local dx, dy = tx - sx, ty - sy
		local len = sqrt(dx * dx + dy * dy)
		if not AVR:InRange((sx + tx) * 0.5, (sy + ty) * 0.5, sz, len * 0.5 + 2) then return end
		local w = (m.beam or 0) * 0.5
		if w <= 0 or len < 0.01 then
			AVR:Line3D(sx, sy, sz, tx, ty, tz)
			return
		end
		-- perpendicular, to the right
		local px, py = dy / len * w, -dx / len * w
		local ax, ay, bx, by = sx + px, sy + py, tx + px, ty + py
		local cx, cy, ex, ey = tx - px, ty - py, sx - px, sy - py
		AVR:Line3D(ax, ay, sz, bx, by, tz)
		AVR:Line3D(bx, by, tz, cx, cy, tz)
		AVR:Line3D(cx, cy, tz, ex, ey, sz)
		AVR:Line3D(ex, ey, sz, ax, ay, sz)
		if m.filled then
			AVR:Tri3D(ax, ay, sz, bx, by, tz, cx, cy, tz)
			AVR:Tri3D(ax, ay, sz, cx, cy, tz, ex, ey, sz)
		end
	end,
	Summary = function(m)
		local w = (m.beam or 0) > 0 and (", " .. Num(m.beam) .. " yd wide") or ""
		if m.unit2 or m.x2 then return "between " .. Where(m) .. w end
		return Num(m.length) .. " yd" .. w .. " " .. Where(m)
	end,
})

-------------------------------------------------------------------------------
-- Donut: a ring between two radii (stand inside the hole, or outside)
-------------------------------------------------------------------------------

AVR:RegisterMeshType("donut", {
	label = "Donut",
	defaults = { inner = 6, radius = 15, unit = "player", filled = true },
	fields = {
		{ key = "inner", label = "Inner radius", kind = "number" },
		{ key = "radius", label = "Outer radius", kind = "number" },
		{ key = "filled", label = "Filled", kind = "bool" },
	},
	Draw = function(m, x, y, z)
		local r1 = m.radius or 15
		local r0 = m.inner or 0
		if r0 > r1 then r0, r1 = r1, r0 end
		AVR:RingSector(x, y, z, r0, r1, 0, 2 * PI, m.segments, m.filled)
	end,
	Summary = function(m) return Num(m.inner) .. "-" .. Num(m.radius) .. " yd " .. Where(m) end,
})

-------------------------------------------------------------------------------
-- Dragon pattern: breath cone in front, tail swipe behind, and the two safe
-- zones at the flanks between them. Angles are whole widths in degrees; the
-- safe zones keep 'safeMargin' degrees away from both hazards. The front
-- cone takes the mesh colour; the tail is yellow, the safe zones green.
-------------------------------------------------------------------------------

AVR:RegisterMeshType("dragon", {
	label = "Dragon pattern",
	alwaysFollow = true, -- a boss's zones turn with the boss, always
	defaults = {
		unit = "target", filled = true,
		frontLength = 30, frontAngle = 60, tailLength = 20, tailAngle = 90,
		safeLength = 25, safeInner = 4, safeMargin = 15,
		r = 1, g = 0.15, b = 0.1, a = 0.8,
	},
	fields = {
		{ key = "frontLength", label = "Front (yd)", kind = "number" },
		{ key = "frontAngle", label = "Front (deg)", kind = "number" },
		{ key = "tailLength", label = "Tail (yd)", kind = "number" },
		{ key = "tailAngle", label = "Tail (deg)", kind = "number" },
		{ key = "safeLength", label = "Safe out (yd)", kind = "number" },
		{ key = "safeInner", label = "Safe in (yd)", kind = "number" },
		{ key = "safeMargin", label = "Safe margin", kind = "number" },
		{ key = "noSafe", label = "No safe zone", kind = "bool" },
		{ key = "filled", label = "Filled", kind = "bool" },
	},
	Draw = function(m, x, y, z, f)
		local fl, tl, sl = m.frontLength or 30, m.tailLength or 20, m.safeLength or 25
		local reach = fl
		if tl > reach then reach = tl end
		if sl > reach then reach = sl end
		if not AVR:InRange(x, y, z, reach) then return end
		local rad = PI / 180
		local fh = (m.frontAngle or 60) * rad * 0.5
		local th = (m.tailAngle or 90) * rad * 0.5
		local a = m.a or 0.8
		if fl > 0 and fh > 0 then
			AVR:SetColor(m.r or 1, m.g or 0.15, m.b or 0.1, a)
			AVR:Sector(x, y, z, fl, f - fh, f + fh, nil, m.filled)
		end
		if tl > 0 and th > 0 then
			AVR:SetColor(1, 0.85, 0.1, a)
			AVR:Sector(x, y, z, tl, f + PI - th, f + PI + th, nil, m.filled)
		end
		if not m.noSafe and sl > 0 then
			local margin = (m.safeMargin or 15) * rad
			local inner = m.safeInner or 0
			if inner >= sl then inner = 0 end
			AVR:SetColor(0.2, 1, 0.3, a)
			-- left flank (counter-clockwise from the front), then the right
			local a0, a1 = f + fh + margin, f + PI - th - margin
			if a1 > a0 then AVR:RingSector(x, y, z, inner, sl, a0, a1, nil, m.filled) end
			a0, a1 = f + PI + th + margin, f + 2 * PI - fh - margin
			if a1 > a0 then AVR:RingSector(x, y, z, inner, sl, a0, a1, nil, m.filled) end
		end
	end,
	Summary = function(m)
		return "front " .. Num(m.frontAngle) .. ", tail " .. Num(m.tailAngle) .. " deg " .. Where(m)
	end,
})

-------------------------------------------------------------------------------
-- Range warning: a circle that turns red while a group member is inside it
-------------------------------------------------------------------------------

AVR:RegisterMeshType("range", {
	label = "Range warning",
	defaults = { radius = 10, unit = "player", markSize = 1.5, r = 0.2, g = 1, b = 0.2, a = 0.8 },
	fields = {
		{ key = "radius", label = "Radius (yd)", kind = "number" },
		{ key = "markSize", label = "Mark size (yd)", kind = "number" },
	},
	Draw = function(m, x, y, z)
		local radius = m.radius or 10
		local r2 = radius * radius
		local me = AVR:ResolveUnit(m.unit or "player")
		local inside = false
		local size = m.markSize or 0
		for _, u in ipairs(AVR:GroupUnits()) do
			if not (me and UnitIsUnit(u, me)) and not UnitIsDeadOrGhost(u) then
				local ux, uy, uz = AVR:UnitPos(u)
				if ux then
					local dx, dy = ux - x, uy - y
					if dx * dx + dy * dy <= r2 then
						if not inside then
							inside = true
							AVR:SetColor(1, 0.1, 0.1, m.a)
						end
						if size > 0 then Hexagon(ux, uy, uz or z, size) end
					end
				end
			end
		end
		AVR:Circle(x, y, z, radius, m.segments, inside)
	end,
	Summary = function(m) return Num(m.radius) .. " yd " .. Where(m) end,
})

-------------------------------------------------------------------------------
-- Group marks: a hexagon under every group member near the anchor
-------------------------------------------------------------------------------

AVR:RegisterMeshType("groupmarks", {
	label = "Group marks",
	defaults = { range = 40, size = 1.5, unit = "player", r = 0.3, g = 0.6, b = 1, a = 0.8 },
	fields = {
		{ key = "range", label = "Within (yd)", kind = "number" },
		{ key = "size", label = "Size (yd)", kind = "number" },
		{ key = "filled", label = "Filled", kind = "bool" },
	},
	Draw = function(m, x, y, z)
		local range = m.range or 40
		local r2 = range * range
		local size = m.size or 1.5
		local me = AVR:ResolveUnit(m.unit or "player")
		for _, u in ipairs(AVR:GroupUnits()) do
			if not (me and UnitIsUnit(u, me)) and not UnitIsDeadOrGhost(u) then
				local ux, uy, uz = AVR:UnitPos(u)
				if ux then
					local dx, dy = ux - x, uy - y
					if dx * dx + dy * dy <= r2 then
						AVR:Circle(ux, uy, uz or z, size, 6, m.filled)
					end
				end
			end
		end
	end,
	Summary = function(m) return "within " .. Num(m.range) .. " yd" end,
})

-------------------------------------------------------------------------------
-- Path: a freehand line, stored as flat world coordinates x1,y1,z1,x2,...
-------------------------------------------------------------------------------

AVR:RegisterMeshType("path", {
	label = "Drawing",
	absolute = true,
	defaults = { r = 1, g = 1, b = 1, a = 0.9 },
	fields = {
		{ key = "closed", label = "Closed", kind = "bool" },
	},
	Draw = function(m)
		local p = m.pts
		if not p then return end
		local n = getn(p)
		if n < 6 then return end
		if not AVR:InRange(p[1], p[2], p[3], 100) then return end
		for i = 1, n - 5, 3 do
			AVR:Line3D(p[i], p[i + 1], p[i + 2], p[i + 3], p[i + 4], p[i + 5])
		end
		if m.closed and n >= 9 then
			AVR:Line3D(p[n - 2], p[n - 1], p[n], p[1], p[2], p[3])
		end
	end,
	Summary = function(m)
		local p = m.pts
		local len = 0
		if p then
			for i = 1, getn(p) - 5, 3 do
				local dx, dy = p[i + 3] - p[i], p[i + 4] - p[i + 1]
				len = len + sqrt(dx * dx + dy * dy)
			end
		end
		return Num(len) .. " yd long"
	end,
})
