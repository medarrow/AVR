--[[ AVR 3D shapes: sphere, cone and cylinder.

	Each can be drawn three ways, combined freely:
	  - as a wireframe (neither "Cut" box ticked);
	  - "Cut terrain": only where the shape meets the ground and buildings
	    (WMO instances and cities included), found with avr.dll 2.2's world
	    trace. Without the DLL the flat plane stands in for it;
	  - "Cut plane": only where it meets the flat plane at the anchor's
	    feet (before the Up offset).
	The cut is the outline of the shape's slice; "Filled" fills the inside.

	How: the shape's footprint is covered by a polar grid. Every grid point
	gets a height (the plane's, or the ground's from a trace straight down)
	and the value of the shape's implicit function there (negative inside).
	Each grid cell is clipped to the inside and the crossings make the
	outline. Ground heights are cached per mesh and redone at most four times
	a second while the shape moves, one shape per frame.
]]

local AVR = AVR
local sin, cos, tan, sqrt, abs, floor, ceil = math.sin, math.cos, math.tan, math.sqrt, math.abs, math.floor, math.ceil
local PI = math.pi
local getn = table.getn

local SEGS = 40            -- grid spokes
local MAX_RINGS = 16
local MAX_REACH = 60       -- yards; bigger shapes are cut on this much footprint
local TERRAIN_INTERVAL = 0.25

local function Num(v)
	if not v then return "?" end
	if v == floor(v) then return string.format("%d", v) end
	return string.format("%.1f", v)
end

local function Where(m)
	if m.unit then return "@" .. m.unit end
	return "pinned"
end

-------------------------------------------------------------------------------
-- Shapes: Prepare(m, x, y, z, f) returns a shape table with
--   F(px, py, pz)   < 0 inside, 0 on the surface (roughly yards)
--   cx, cy, reach   footprint circle for the grid
--   zTop, zBottom   height span
--   Wire()          the wireframe
-------------------------------------------------------------------------------

local shapes = {}

local function Circle3(cx, cy, cz, ax, ay, az, bx, by, bz, r, segs)
	-- circle in the plane of unit vectors a and b
	local step = 2 * PI / segs
	local lx, ly, lz = cx + ax * r, cy + ay * r, cz + az * r
	for i = 1, segs do
		local c, s = cos(i * step) * r, sin(i * step) * r
		local nx, ny, nz = cx + ax * c + bx * s, cy + ay * c + by * s, cz + az * c + bz * s
		AVR:Line3D(lx, ly, lz, nx, ny, nz)
		lx, ly, lz = nx, ny, nz
	end
end

shapes.sphere = function(m, x, y, z, f)
	local R = m.radius or 8
	local sh = { cx = x, cy = y, reach = R, zTop = z + R, zBottom = z - R }
	sh.F = function(px, py, pz)
		local dx, dy, dz = px - x, py - y, pz - z
		return sqrt(dx * dx + dy * dy + dz * dz) - R
	end
	sh.Wire = function()
		local c, s = cos(f), sin(f)
		Circle3(x, y, z, 1, 0, 0, 0, 1, 0, R, 32)
		local rr = R * 0.866
		Circle3(x, y, z + R * 0.5, 1, 0, 0, 0, 1, 0, rr, 24)
		Circle3(x, y, z - R * 0.5, 1, 0, 0, 0, 1, 0, rr, 24)
		Circle3(x, y, z, c, s, 0, 0, 0, 1, R, 32)
		Circle3(x, y, z, -s, c, 0, 0, 0, 1, R, 32)
	end
	return sh
end

shapes.cylinder = function(m, x, y, z, f)
	local R, H = m.radius or 8, m.height or 10
	if H < 0 then z, H = z + H, -H end
	local top = z + H
	local sh = { cx = x, cy = y, reach = R, zTop = top, zBottom = z }
	sh.F = function(px, py, pz)
		local dx, dy = px - x, py - y
		local v = sqrt(dx * dx + dy * dy) - R
		local a, b = z - pz, pz - top
		if a > v then v = a end
		if b > v then v = b end
		return v
	end
	sh.Wire = function()
		Circle3(x, y, z, 1, 0, 0, 0, 1, 0, R, 32)
		Circle3(x, y, top, 1, 0, 0, 0, 1, 0, R, 32)
		for i = 0, 7 do
			local a = f + i * PI / 4
			local px, py = x + cos(a) * R, y + sin(a) * R
			AVR:Line3D(px, py, z, px, py, top)
		end
	end
	return sh
end

-- Apex at the anchor; the axis leaves it along the facing (turned by 'dir')
-- and tilted by 'pitch' (+ = up, -90 = straight down, 90 = straight up).
shapes.cone3d = function(m, x, y, z, f)
	local L = m.length or 15
	local half = (m.angle or 40) * PI / 360
	if half > 1.45 then half = 1.45 elseif half < 0.02 then half = 0.02 end
	local yaw = f - (m.dir or 0) * PI / 180
	local pitch = (m.pitch or 0) * PI / 180
	local cp = cos(pitch)
	local ax, ay, az = cp * cos(yaw), cp * sin(yaw), sin(pitch)
	local ch, shh = cos(half), sin(half)
	local slant = L / ch
	local rBase = L * tan(half)
	-- footprint: the circle around the base centre's ground point that holds
	-- the apex and the whole base
	local bx, by, bz = x + ax * L, y + ay * L, z + az * L
	local mx, my = (x + bx) * 0.5, (y + by) * 0.5
	local hd = sqrt((bx - x) * (bx - x) + (by - y) * (by - y)) * 0.5
	local sh = { cx = mx, cy = my, reach = hd + rBase + 0.5 }
	local zt, zb = z, z
	if bz + rBase > zt then zt = bz + rBase end
	if bz - rBase < zb then zb = bz - rBase end
	sh.zTop, sh.zBottom = zt, zb
	sh.F = function(px, py, pz)
		local vx, vy, vz = px - x, py - y, pz - z
		local t = vx * ax + vy * ay + vz * az
		local qx, qy, qz = vx - ax * t, vy - ay * t, vz - az * t
		local perp = sqrt(qx * qx + qy * qy + qz * qz)
		local v = perp * ch - t * shh -- distance to the side
		if -t > v then v = -t end
		if t - L > v then v = t - L end
		return v
	end
	sh.Wire = function()
		-- two vectors across the axis
		local ux, uy, uz = -sin(yaw), cos(yaw), 0
		local wx, wy, wz = ay * uz - az * uy, az * ux - ax * uz, ax * uy - ay * ux
		Circle3(bx, by, bz, ux, uy, uz, wx, wy, wz, rBase, 32)
		for i = 0, 7 do
			local a = i * PI / 4
			local c, s = cos(a) * rBase, sin(a) * rBase
			AVR:Line3D(x, y, z, bx + ux * c + wx * s, by + uy * c + wy * s, bz + uz * c + wz * s)
		end
	end
	sh.slant = slant
	return sh
end

-------------------------------------------------------------------------------
-- Cutting
-------------------------------------------------------------------------------

-- Grid point arrays, reused: positions, heights, F values.
local gx, gy, gz, gf = {}, {}, {}, {}

-- Index of grid point (ring i >= 1, spoke j 1..SEGS); 1 is the centre.
local function Idx(i, j)
	return 1 + (i - 1) * SEGS + j
end

-- Fills the grid for a shape: heights from 'heights' (a cached list, ground)
-- or the plane at zPlane. Returns the number of rings.
local function Grid(sh, rings, heights, zPlane, cx, cy, reach)
	gx[1], gy[1] = cx, cy
	local n = 1
	for i = 1, rings do
		local r = reach * i / rings
		for j = 1, SEGS do
			local a = j * 2 * PI / SEGS
			n = n + 1
			gx[n], gy[n] = cx + cos(a) * r, cy + sin(a) * r
		end
	end
	for k = 1, n do
		local h = zPlane
		if heights then h = heights[k] end
		if h then
			gz[k] = h
			gf[k] = sh.F(gx[k], gy[k], h)
		else
			-- no surface here: outside, at a height that keeps lines tidy
			gz[k] = zPlane or sh.zBottom
			gf[k] = 1
		end
	end
	return n
end

local px, py, pz, pf = {}, {}, {}, {}
local cxs, cys, czs = {}, {}, {}

-- Clips one grid cell (polygon of 3 or 4 grid indices) to the inside,
-- drawing the outline crossings and, when filled, the inside.
local function Cell(n, a, b, c, d, filled)
	px[1], px[2], px[3] = a, b, c
	px[4] = d
	-- any inside at all?
	local fa, fb, fc = gf[a], gf[b], gf[c]
	local fd = d and gf[d] or fa
	if fa > 0 and fb > 0 and fc > 0 and fd > 0 then return end
	local allIn = fa <= 0 and fb <= 0 and fc <= 0 and fd <= 0
	if allIn then
		if filled then
			AVR:Tri3D(gx[a], gy[a], gz[a], gx[b], gy[b], gz[b], gx[c], gy[c], gz[c])
			if d then AVR:Tri3D(gx[a], gy[a], gz[a], gx[c], gy[c], gz[c], gx[d], gy[d], gz[d]) end
		end
		return
	end
	local m = 0          -- clipped polygon size
	local nc = 0         -- crossings
	local pendX, pendY, pendZ, firstX, firstY, firstZ
	for k = 1, n do
		local i = px[k]
		local j = px[k + 1]
		if k == n then j = px[1] end
		local fi, fj = gf[i], gf[j]
		if fi <= 0 then
			m = m + 1
			cxs[m], cys[m], czs[m] = gx[i], gy[i], gz[i]
		end
		if (fi <= 0) ~= (fj <= 0) then
			local t = fi / (fi - fj)
			local x = gx[i] + (gx[j] - gx[i]) * t
			local y = gy[i] + (gy[j] - gy[i]) * t
			local z = gz[i] + (gz[j] - gz[i]) * t
			m = m + 1
			cxs[m], cys[m], czs[m] = x, y, z
			if fi <= 0 then
				-- leaving the inside: the outline starts here
				pendX, pendY, pendZ = x, y, z
			elseif pendX then
				AVR:Line3D(pendX, pendY, pendZ, x, y, z)
				pendX = nil
			else
				firstX, firstY, firstZ = x, y, z
			end
		end
	end
	if pendX and firstX then AVR:Line3D(pendX, pendY, pendZ, firstX, firstY, firstZ) end
	if filled and m >= 3 then
		for k = 2, m - 1 do
			AVR:Tri3D(cxs[1], cys[1], czs[1], cxs[k], cys[k], czs[k], cxs[k + 1], cys[k + 1], czs[k + 1])
		end
	end
end

local function Contour(rings, filled)
	for j = 1, SEGS do
		local j2 = j + 1
		if j2 > SEGS then j2 = 1 end
		Cell(3, 1, Idx(1, j), Idx(1, j2), nil, filled)
	end
	for i = 1, rings - 1 do
		for j = 1, SEGS do
			local j2 = j + 1
			if j2 > SEGS then j2 = 1 end
			Cell(4, Idx(i, j), Idx(i + 1, j), Idx(i + 1, j2), Idx(i, j2), filled)
		end
	end
end

local function Rings(reach)
	local r = ceil(reach / 1.5)
	if r < 4 then r = 4 elseif r > MAX_RINGS then r = MAX_RINGS end
	return r
end

-- Ground heights per mesh, kept while the shape stays put.
local cache = setmetatable({}, { __mode = "k" })
local lastTerrainFrame = -1

-- Returns the cached grid { heights, cx, cy, reach, rings } for a mesh,
-- traced anew when the shape moved and the last trace is old enough. Between
-- traces the old grid is used with the shape where it is now.
local function TerrainHeights(m, sh, rings)
	local c = cache[m]
	local key = string.format("%.1f/%.1f/%.1f/%.1f/%.1f/%d", sh.cx, sh.cy, sh.reach, sh.zTop, sh.zBottom, rings)
	local now = GetTime()
	-- one shape's traces per rendered frame (avr.dll counts the frames)
	local frameNo = CamInfo.Frame and CamInfo.Frame() or now
	if c and c.rings == rings then
		if c.key == key or now - c.time < TERRAIN_INTERVAL or lastTerrainFrame == frameNo then return c end
	end
	if lastTerrainFrame == frameNo then return nil end
	lastTerrainFrame = frameNo
	-- trace from a little above the shape to a little below it (the DLL
	-- refuses traces longer than 150 yards)
	local top, bottom = sh.zTop + 2, sh.zBottom - 2
	if top - bottom > 140 then bottom = top - 140 end
	local heights = {}
	local reach = sh.reach
	local Ground = CamInfo.Ground
	heights[1] = Ground(sh.cx, sh.cy, top, bottom)
	local n = 1
	for i = 1, rings do
		local r = reach * i / rings
		for j = 1, SEGS do
			local a = j * 2 * PI / SEGS
			n = n + 1
			heights[n] = Ground(sh.cx + cos(a) * r, sh.cy + sin(a) * r, top, bottom)
		end
	end
	c = { key = key, time = now, heights = heights, rings = rings, cx = sh.cx, cy = sh.cy, reach = reach }
	cache[m] = c
	return c
end

local function DrawVolume(kind, m, x, y, z, f)
	local sh = shapes[kind](m, x, y, z, f)
	local bound = sh.reach
	if sh.slant and sh.slant > bound then bound = sh.slant end
	if not AVR:InRange(sh.cx, sh.cy, z, bound) then return end
	local cutT, cutP = m.cutTerrain, m.cutPlane
	if not cutT and not cutP then
		sh.Wire()
		return
	end
	-- the grid reaches a little past the footprint so its rim is crossed
	if sh.reach > MAX_REACH then sh.reach = MAX_REACH end
	sh.reach = sh.reach * 1.06 + 0.3
	local rings = Rings(sh.reach)
	local base = z - (m.oz or 0) -- the anchor's feet
	if cutP or not AVR:HasTrace() then
		Grid(sh, rings, nil, base, sh.cx, sh.cy, sh.reach)
		Contour(rings, m.filled)
	end
	if cutT and AVR:HasTrace() then
		local c = TerrainHeights(m, sh, rings)
		if c then
			Grid(sh, rings, c.heights, nil, c.cx, c.cy, c.reach)
			Contour(rings, m.filled)
		end
	end
end

-------------------------------------------------------------------------------
-- Mesh types
-------------------------------------------------------------------------------

local cutFields = {
	{ key = "cutTerrain", label = "Cut terrain", kind = "bool" },
	{ key = "cutPlane", label = "Cut plane", kind = "bool" },
	{ key = "filled", label = "Filled", kind = "bool" },
}

local function Fields(own)
	local t = {}
	for _, f in ipairs(own) do table.insert(t, f) end
	for _, f in ipairs(cutFields) do table.insert(t, f) end
	return t
end

local function CutText(m)
	local t = {}
	if m.cutTerrain then table.insert(t, AVR:HasTrace() and "terrain" or "terrain (plane)") end
	if m.cutPlane then table.insert(t, "plane") end
	if getn(t) == 0 then return "" end
	return ", cut " .. table.concat(t, "+")
end

AVR:RegisterMeshType("sphere", {
	label = "Sphere (3D)",
	defaults = { radius = 8, unit = "player", cutTerrain = true },
	fields = Fields({
		{ key = "radius", label = "Radius (yd)", kind = "number" },
	}),
	Draw = function(m, x, y, z, f) DrawVolume("sphere", m, x, y, z, f) end,
	Summary = function(m) return Num(m.radius) .. " yd" .. CutText(m) .. " " .. Where(m) end,
})

AVR:RegisterMeshType("cone3d", {
	label = "Cone (3D)",
	defaults = { length = 15, angle = 40, pitch = 0, unit = "player", followRotation = true, cutTerrain = true },
	fields = Fields({
		{ key = "length", label = "Length (yd)", kind = "number" },
		{ key = "angle", label = "Angle (deg)", kind = "number" },
		{ key = "pitch", label = "Tilt (deg)", kind = "number" },
		{ key = "dir", label = "Turn (deg)", kind = "number" },
	}),
	Draw = function(m, x, y, z, f) DrawVolume("cone3d", m, x, y, z, f) end,
	Summary = function(m)
		return Num(m.length) .. " yd, " .. Num(m.angle) .. " deg" .. CutText(m) .. " " .. Where(m)
	end,
})

AVR:RegisterMeshType("cylinder", {
	label = "Cylinder (3D)",
	defaults = { radius = 8, height = 10, oz = -2, unit = "player", cutTerrain = true },
	fields = Fields({
		{ key = "radius", label = "Radius (yd)", kind = "number" },
		{ key = "height", label = "Height (yd)", kind = "number" },
	}),
	Draw = function(m, x, y, z, f) DrawVolume("cylinder", m, x, y, z, f) end,
	Summary = function(m)
		return Num(m.radius) .. "x" .. Num(m.height) .. " yd" .. CutText(m) .. " " .. Where(m)
	end,
})
