-- FrameBench: records every frame time. Each capture is saved as one string
-- "FB1|key=value|...|frames=us,us,..." that tools/wowbench/bench.py parses.
local COUNTDOWN = 5
local CVARS = { "gxApi", "vsync", "useMaxFPS", "maxFPS", "useMaxFPSBk", "useTargetFPS", "targetFPS",
    "RenderScale", "graphicsQuality", "gxMaximize", "LowLatencyMode", "ResampleQuality" }

local now = GetTimePreciseSec or function() return debugprofilestop() / 1000 end
local frame = CreateFrame("Frame")
local run

local function say(text) print("|cff66ccffFrameBench:|r " .. text) end

local function clean(v) return (tostring(v):gsub('[|"\\\n]', " ")) end

local function cvar(name)
    local get = (C_CVar and C_CVar.GetCVar) or GetCVar
    local ok, v = pcall(get, name)
    return ok and v or nil
end

local function finish()
    frame:SetScript("OnUpdate", nil)
    local r = run
    run = nil
    if not r.frames or #r.frames == 0 then return say("cancelled.") end
    local fields = { "FB1" }
    local function add(k, v) fields[#fields + 1] = k .. "=" .. clean(v) end
    add("label", r.label)
    add("start", r.epoch)
    add("stop", time())
    add("elapsed", string.format("%.3f", r.last - r.began))
    local version, build = GetBuildInfo()
    add("build", version .. "." .. build)
    local w, h = GetPhysicalScreenSize()
    add("screen", w .. "x" .. h)
    add("zone", GetZoneText() .. " / " .. GetSubZoneText())
    local _, _, home, world = GetNetStats()
    add("latency", home .. "/" .. world)
    for _, name in ipairs(CVARS) do
        local v = cvar(name)
        if v then add("cvar_" .. name, v) end
    end
    add("frames", table.concat(r.frames, ","))
    FrameBenchDB = FrameBenchDB or {}
    FrameBenchDB[#FrameBenchDB + 1] = table.concat(fields, "|")
    say(string.format("'%s' done: %d frames, %.1f fps average. Type /reload (or log out) to write it to disk.",
        r.label, #r.frames, #r.frames / (r.last - r.began)))
    if PlaySound and SOUNDKIT then PlaySound(SOUNDKIT.READY_CHECK) end
end

local function tick()
    local t = now()
    if not run.began then
        if t < run.go then return end
        run.began, run.last, run.epoch, run.frames = t, t, time(), {}
        say("recording " .. run.seconds .. " s.")
        return
    end
    run.frames[#run.frames + 1] = math.floor((t - run.last) * 1000000 + 0.5)
    run.last = t
    if t - run.began >= run.seconds then finish() end
end

-- /reload, logout and quit save a capture that is still recording, so it is not lost
frame:RegisterEvent("PLAYER_LOGIN")
frame:RegisterEvent("PLAYER_LOGOUT")
frame:SetScript("OnEvent", function(_, event)
    if event == "PLAYER_LOGIN" then
        say(string.format("ready, %d captures saved. Type /bench 120 <scene name>.", FrameBenchDB and #FrameBenchDB or 0))
    elseif run then
        finish()
    end
end)

SLASH_FRAMEBENCH1 = "/bench"
SlashCmdList.FRAMEBENCH = function(msg)
    local first, rest = msg:match("^%s*(%S*)%s*(.-)%s*$")
    if first == "stop" then
        if run then finish() else say("nothing is recording.") end
        return
    end
    if first == "clear" then
        FrameBenchDB = {}
        return say("saved captures cleared.")
    end
    local seconds, label = tonumber(first), rest
    if not seconds then seconds, label = 120, msg:match("^%s*(.-)%s*$") end
    if label == "" then label = "scene" end
    if run then return say("already recording. /bench stop ends it.") end
    run = { seconds = seconds, label = label, go = now() + COUNTDOWN }
    say(string.format("'%s' starts in %d s and records %d s.", label, COUNTDOWN, seconds))
    frame:SetScript("OnUpdate", tick)
end
