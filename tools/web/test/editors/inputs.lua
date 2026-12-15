-- inputs.lua: input map from the sp-1ral input mapper (tools/web/editors/input.html).
-- main.lua (permissions "input", "fader"):
--   assert(load(files["inputs.lua"]))()({name = function(v) ... end, ...})
-- It owns input.on for the keys below (an input.on of the same key in main.lua replaces the
-- mapping). Call the returned function once; a later call only swaps the actions table.
-- press/long fire when all keys of a mapping are held; release on a single key's release;
-- a fader mapping fires with the value when the fader enters [lo, hi] (checked every 50 ms).
-- Timers: one 10 ms poller if there are long presses or faders, else none.
-- The safety kit acts on Track 1 + Track 4 (exit) and Function held 3 s whatever a mod does;
-- a mapping on Track 1 or Track 4 alone also fires when the user leaves.
local keys = {
  {on = "press", ms = 0, action = "next", "track_2"},
  {on = "release", ms = 0, action = "stop", "track_3"},
  {on = "long", ms = 600, action = "reset", "play"},
  {on = "press", ms = 0, action = "both", "track_2", "track_3"},
}
local faders = {
  {fader = 1, lo = 0.5, hi = 1, action = "high"},
}
local poll = true

local held, start, inside, act, now, bound = {}, {}, {}, {}, 0, false

local function fire(name, v)
  local f = act[name]
  if f then f(v) end
end

local function all(m)
  for _, k in ipairs(m) do
    if not held[k] then return false end
  end
  return true
end

local function has(m, key)
  for _, k in ipairs(m) do
    if k == key then return true end
  end
  return false
end

local function on_key(key, down)
  held[key] = down or nil
  for i, m in ipairs(keys) do
    if has(m, key) then
      start[i] = nil
      if down and all(m) and m.on == "press" then fire(m.action) end
      if down and all(m) and m.on == "long" then start[i] = now end
      if not down and m.on == "release" then fire(m.action) end
    end
  end
end

local function tick()
  now = now + 10
  for i, s in pairs(start) do
    if now - s >= keys[i].ms then
      start[i] = nil
      fire(keys[i].action)
    end
  end
  if now % 50 ~= 0 then return end
  for i, m in ipairs(faders) do
    local v = fader.get(m.fader)
    local now_in = v >= m.lo and v <= m.hi
    if now_in and not inside[i] then fire(m.action, v) end
    inside[i] = now_in
  end
end

return function(actions)
  act = actions
  if bound then return end
  bound = true
  local seen = {}
  for _, m in ipairs(keys) do
    for _, k in ipairs(m) do
      if not seen[k] then input.on(k, function(down) on_key(k, down) end) end
      seen[k] = true
    end
  end
  if poll then timer.every(10, tick) end
end
