--[[ AVR scene sharing over the addon channel.

	A scene is serialized to text, cut into chunks and sent to the party or
	raid. Incoming data is parsed, never executed, and only known mesh types
	and plain values get through. What receivers do with it is their choice
	(settings.share): add it straight away ("auto"), ask ("ask") or ignore it
	("never"). A scene shared with "Sync" on is sent again whenever its owner
	changes it, and replaces the copy a receiver already has.

	Leader lock: a raid (or party) leader running AVR 1.4+ can allow only
	themself, or themself and their assists, to share drawings
	(settings.lock / lockAssists). The leader announces it; everyone's AVR
	then ignores drawings from anyone else. A leader without AVR (or with an
	older one) announces nothing, and anyone may share.

	Raid markers are always taken from the leader and assists (in a party,
	from anyone), whatever settings.share says.

	Wire formats:
	  scene chunk   <id>:<index>:<total>:<data>
	  marker        M:<n>:<x>:<y>:<z>:<map>   (n 1..8)   M:<n>:-  (clear; n 0 = all)
	  leader lock   L:<lock 0/1>:<assists 0/1>
	  query         Q                         (the leader answers with L)
	Serialized values:  n<number>;   s<length>:<text>   T   F   {<key><value>...}
]]

local AVR = AVR
local getn, tinsert, tremove = table.getn, table.insert, table.remove

local PREFIX = "AVR"
local CHUNK = 200
local MAX_CHUNKS = 150
local SEND_INTERVAL = 0.2

-------------------------------------------------------------------------------
-- Serialization
-------------------------------------------------------------------------------

local function Ser(v, out)
	local t = type(v)
	if t == "number" then
		if v == math.floor(v) then
			tinsert(out, "n" .. string.format("%d", v) .. ";")
		else
			tinsert(out, "n" .. string.format("%.2f", v) .. ";")
		end
	elseif t == "string" then
		tinsert(out, "s" .. string.len(v) .. ":" .. v)
	elseif t == "boolean" then
		tinsert(out, v and "T" or "F")
	elseif t == "table" then
		tinsert(out, "{")
		for k, x in pairs(v) do
			local tk, tx = type(k), type(x)
			if (tk == "number" or tk == "string")
				and (tx == "number" or tx == "string" or tx == "boolean" or tx == "table") then
				Ser(k, out)
				Ser(x, out)
			end
		end
		tinsert(out, "}")
	end
end

-- Returns value, nextPos; nil on malformed input.
local function Des(s, pos, depth)
	local c = string.sub(s, pos, pos)
	if c == "n" then
		local e = string.find(s, ";", pos, true)
		if not e then return nil end
		local n = tonumber(string.sub(s, pos + 1, e - 1))
		if not n then return nil end
		return n, e + 1
	elseif c == "s" then
		local e = string.find(s, ":", pos, true)
		if not e then return nil end
		local len = tonumber(string.sub(s, pos + 1, e - 1))
		if not len or len < 0 or e + len > string.len(s) then return nil end
		return string.sub(s, e + 1, e + len), e + len + 1
	elseif c == "T" then
		return true, pos + 1
	elseif c == "F" then
		return false, pos + 1
	elseif c == "{" then
		if depth > 4 then return nil end
		local t = {}
		pos = pos + 1
		while true do
			if pos > string.len(s) then return nil end
			if string.sub(s, pos, pos) == "}" then return t, pos + 1 end
			local k, v
			k, pos = Des(s, pos, depth + 1)
			if k == nil or type(k) == "table" or type(k) == "boolean" then return nil end
			v, pos = Des(s, pos, depth + 1)
			if v == nil then return nil end
			t[k] = v
		end
	end
	return nil
end

-------------------------------------------------------------------------------
-- Sending
-------------------------------------------------------------------------------

local queue = {}
local sender = CreateFrame("Frame")
local wait = 0
sender:Hide()
sender:SetScript("OnUpdate", function()
	wait = wait + arg1
	if wait < SEND_INTERVAL then return end
	wait = 0
	local item = tremove(queue, 1)
	if not item then
		sender:Hide()
		return
	end
	SendAddonMessage(PREFIX, item.msg, item.channel)
end)

function AVR:GroupChannel()
	if GetNumRaidMembers() > 0 then return "RAID" end
	if GetNumPartyMembers() > 0 then return "PARTY" end
	return nil
end

-- Short control messages go before queued scene chunks.
function AVR:SendControl(msg)
	local channel = self:GroupChannel()
	if not channel then return end
	tinsert(queue, 1, { channel = channel, msg = msg })
	sender:Show()
end

-------------------------------------------------------------------------------
-- Ranks and the leader lock
-------------------------------------------------------------------------------

-- 2 = leader, 1 = assist, 0 = member, nil = not in your group.
function AVR:Rank(name)
	if not name then return nil end
	local n = GetNumRaidMembers()
	if n > 0 then
		for i = 1, n do
			local rname, rank = GetRaidRosterInfo(i)
			if rname == name then return rank or 0 end
		end
		return nil
	end
	if GetNumPartyMembers() == 0 then return nil end
	if name == UnitName("player") then return IsPartyLeader() and 2 or 0 end
	for i = 1, GetNumPartyMembers() do
		local u = "party" .. i
		if UnitName(u) == name then return UnitIsPartyLeader(u) and 2 or 0 end
	end
	return nil
end

function AVR:LeaderName()
	local n = GetNumRaidMembers()
	if n > 0 then
		for i = 1, n do
			local rname, rank = GetRaidRosterInfo(i)
			if rank == 2 then return rname end
		end
		return nil
	end
	if GetNumPartyMembers() == 0 then return nil end
	if IsPartyLeader() then return UnitName("player") end
	for i = 1, GetNumPartyMembers() do
		if UnitIsPartyLeader("party" .. i) then return UnitName("party" .. i) end
	end
	return nil
end

--[[ The lock in force: locked, assistsToo, leaderName, leaderHasAVR.
	Yours when you lead; the leader's last announcement otherwise; open when
	the leader has not announced (no AVR, or an old one). ]]
function AVR:LockState()
	local leader = self:LeaderName()
	if not leader then return false, false, nil, false end
	if leader == UnitName("player") then
		return self.settings.lock and true or false, self.settings.lockAssists and true or false, leader, true
	end
	local l = self.leaderLock
	if l and l.name == leader then return l.lock, l.assists, leader, true end
	return false, false, leader, false
end

-- May this group member share drawings right now?
function AVR:MayShare(name)
	local locked, assists = self:LockState()
	if not locked then return true end
	local rank = self:Rank(name)
	return rank == 2 or (rank == 1 and assists)
end

-- May this group member place raid markers? (yourself out of a group: yes)
function AVR:MayMark(name)
	if GetNumRaidMembers() > 0 then
		local rank = self:Rank(name)
		return rank and rank >= 1
	end
	return true
end

local lastAnnounce, lastQuery, lastLeader = 0, 0, nil

function AVR:AnnounceLock()
	if self:LeaderName() ~= UnitName("player") then return end
	lastAnnounce = GetTime()
	self:SendControl("L:" .. (self.settings.lock and 1 or 0) .. ":" .. (self.settings.lockAssists and 1 or 0))
end

function AVR:OnRosterChanged()
	if not self.settings then return end
	local leader = self:LeaderName()
	if not leader then
		self.leaderLock, lastLeader = nil, nil
		return
	end
	local me = UnitName("player")
	if leader == me then
		if leader ~= lastLeader or GetTime() - lastAnnounce > 30 then self:AnnounceLock() end
	elseif leader ~= lastLeader and GetTime() - lastQuery > 10 then
		lastQuery = GetTime()
		self:SendControl("Q")
	end
	lastLeader = leader
end

-------------------------------------------------------------------------------
-- Scenes
-------------------------------------------------------------------------------

-- quiet: no chat lines (automatic sync).
function AVR:ShareScene(scene, quiet)
	scene = scene or self:GetScene()
	local channel = self:GroupChannel()
	if not channel then
		if not quiet then self:Print("You are not in a group - nobody to share with.") end
		return
	end
	if not self:MayShare(UnitName("player")) then
		if not quiet then
			local _, assists, leader = self:LockState()
			self:Print("Drawing sync is locked by " .. tostring(leader)
				.. (assists and " (leader and assists only)." or " (leader only)."))
		end
		return
	end
	if getn(scene.meshes) == 0 and not scene.sync then
		if not quiet then self:Print("Scene '" .. scene.name .. "' is empty.") end
		return
	end

	local out = {}
	Ser({ name = scene.name, meshes = scene.meshes, sync = scene.sync and true or nil }, out)
	local data = table.concat(out)
	local len = string.len(data)
	local total = math.ceil(len / CHUNK)
	if total > MAX_CHUNKS then
		self:Print("Scene '" .. scene.name .. "' is too large to share.")
		return
	end
	local id = math.random(100000, 999999)
	for i = 1, total do
		tinsert(queue, {
			channel = channel,
			msg = id .. ":" .. i .. ":" .. total .. ":" .. string.sub(data, (i - 1) * CHUNK + 1, i * CHUNK),
		})
	end
	sender:Show()
	if not quiet then self:Print("Sharing scene '" .. scene.name .. "' with your " .. string.lower(channel) .. ".") end
end

-- Scenes with Sync on are sent again two seconds after the last change.
local syncAt
local syncFrame = CreateFrame("Frame")
syncFrame:Hide()
syncFrame:SetScript("OnUpdate", function()
	if not syncAt or GetTime() < syncAt then return end
	syncAt = nil
	this:Hide()
	local scene = AVR:GetScene()
	if scene and scene.sync then AVR:ShareScene(scene, true) end
end)

function AVR:SceneChanged()
	if not self.db then return end
	local scene = self:GetScene()
	if not scene or not scene.sync or not self:GroupChannel() then return end
	if not self:MayShare(UnitName("player")) then return end
	syncAt = GetTime() + 2
	syncFrame:Show()
end

-------------------------------------------------------------------------------
-- Receiving
-------------------------------------------------------------------------------

local incoming = {} -- sender .. id -> { total = n, got = n, parts = {} }
local pending       -- scene waiting for the accept popup

-- Finite and inside the world; everything else (inf, nan, absurd sizes) is
-- dropped rather than drawn.
local function GoodNumber(v)
	return v == v and v > -100000 and v < 100000
end

-- Keeps only what a mesh may legitimately contain.
local function Sanitize(scene)
	if type(scene) ~= "table" or type(scene.meshes) ~= "table" then return nil end
	local clean = { name = "Shared", visible = true, meshes = {} }
	if type(scene.name) == "string" then clean.name = string.sub(scene.name, 1, 40) end
	if scene.sync == true then clean.sync = true end
	for _, m in ipairs(scene.meshes) do
		if type(m) == "table" and type(m.type) == "string" and AVR.types[m.type] then
			local c = {}
			for k, v in pairs(m) do
				local tv = type(v)
				if k == "expires" then
					-- timing belongs to the receiver
				elseif type(k) == "string" and tv == "number" then
					if GoodNumber(v) then c[k] = v end
				elseif type(k) == "string" and tv == "boolean" then
					c[k] = v
				elseif type(k) == "string" and tv == "string" then
					c[k] = string.sub(v, 1, 40)
				elseif k == "pts" and tv == "table" then
					local pts = {}
					for i, p in ipairs(v) do
						if type(p) ~= "number" or not GoodNumber(p) or i > 600 then break end
						pts[i] = p
					end
					-- whole points only
					for i = getn(pts), getn(pts) - math.mod(getn(pts), 3) + 1, -1 do pts[i] = nil end
					c.pts = pts
				end
			end
			tinsert(clean.meshes, c)
			if getn(clean.meshes) >= 100 then break end
		end
	end
	if getn(clean.meshes) == 0 and not clean.sync then return nil end
	return clean
end

StaticPopupDialogs["AVR_ACCEPT_SCENE"] = {
	text = "%s wants to share the AVR scene '%s' with you. Accept?",
	button1 = TEXT(ACCEPT),
	button2 = TEXT(DECLINE),
	OnAccept = function()
		if not pending then return end
		local scene = pending.scene
		scene.name = scene.name .. " (" .. pending.from .. ")"
		scene.from, scene.sync = pending.from, nil
		local i = AVR:FindScene(scene.name)
		if i then
			AVR.db.scenes[i] = scene
			AVR.db.current = i
		else
			tinsert(AVR.db.scenes, scene)
			AVR.db.current = getn(AVR.db.scenes)
		end
		pending = nil
		AVR:Changed()
		AVR:Print("Added scene '" .. scene.name .. "'.")
	end,
	OnCancel = function() pending = nil end,
	timeout = 60,
	whileDead = 1,
	hideOnEscape = 1,
}

local function OnControl(self, msg, from)
	local kind = string.sub(msg, 1, 1)
	if kind == "M" then
		if not self:MayMark(from) or not self.OnMarkerMessage then return end
		self:OnMarkerMessage(string.sub(msg, 3), from)
	elseif kind == "L" then
		local _, _, lock, assists = string.find(msg, "^L:([01]):([01])")
		if lock and self:Rank(from) == 2 then
			local was = self.leaderLock
			self.leaderLock = { name = from, lock = lock == "1", assists = assists == "1" }
			if self.settings.share ~= "never" and (not was or was.name ~= from or was.lock ~= (lock == "1")) then
				if lock == "1" then
					self:Print(from .. " locked drawing sync to the leader" .. (assists == "1" and " and assists." or "."))
				elseif was and was.lock then
					self:Print(from .. " unlocked drawing sync.")
				end
			end
			self:RefreshGUI()
		end
	elseif msg == "Q" then
		self:AnnounceLock()
	end
end

-- Adds or updates a received scene. Returns true when it was handled
-- without asking.
local function TakeScene(self, scene, from, ask)
	local name = scene.name .. " (" .. from .. ")"
	local i = self:FindScene(name)
	if ask and not (i and scene.sync) then return false end
	scene.name = name
	scene.from = from
	scene.sync = nil -- the receiver's copy does not send itself on
	if i then
		-- an update: keep the receiver's choice of showing it
		scene.visible = self.db.scenes[i].visible
		self.db.scenes[i] = scene
		self:RefreshGUI()
		return true
	end
	tinsert(self.db.scenes, scene)
	self:Print("Received the scene '" .. name .. "'.")
	self:RefreshGUI()
	return true
end

function AVR:OnAddonMessage(prefix, msg, channel, from)
	if prefix ~= PREFIX or not from or from == UnitName("player") then return end
	if channel ~= "RAID" and channel ~= "PARTY" then return end
	if not self.settings then return end
	if not string.find(msg, "^%d") then
		OnControl(self, msg, from)
		return
	end
	if self.settings.share == "never" then return end
	if not self:MayShare(from) then return end

	local _, _, id, idx, total, data = string.find(msg, "^(%d+):(%d+):(%d+):(.*)$")
	if not id then return end
	idx, total = tonumber(idx), tonumber(total)
	if total < 1 or total > MAX_CHUNKS or idx < 1 or idx > total then return end

	-- transfers that stopped arriving are dropped after a minute
	local now = GetTime()
	for k, r in pairs(incoming) do
		if now - r.time > 60 then incoming[k] = nil end
	end

	local key = from .. ":" .. id
	local rec = incoming[key]
	if not rec then
		rec = { total = total, got = 0, parts = {}, time = now }
		incoming[key] = rec
	end
	if rec.total ~= total then
		incoming[key] = nil
		return
	end
	if not rec.parts[idx] then
		rec.parts[idx] = data
		rec.got = rec.got + 1
	end
	if rec.got < rec.total then return end

	incoming[key] = nil
	local value = Des(table.concat(rec.parts), 1, 0)
	local scene = Sanitize(value)
	if not scene then return end
	if TakeScene(self, scene, from, self.settings.share == "ask") then return end
	-- one offer at a time; an unanswered one lapses with its popup
	if pending and GetTime() - pending.time < 65 then return end
	pending = { scene = scene, from = from, time = GetTime() }
	StaticPopup_Show("AVR_ACCEPT_SCENE", from, scene.name)
end
