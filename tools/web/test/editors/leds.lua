-- leds.lua: LED animation from the sp-1ral LED designer (tools/web/editors/led.html).
-- main.lua (permission "led"): local anim = assert(load(files["leds.lua"]))(); anim.play()
-- play() (re)starts at frame 1, stop() ends it; uses one timer while playing.
-- A frame is 10 bytes: ms / 10 (2 bytes, high first), then duty x 100 of LED 1..8
-- (LED 1..4 = Track 1..4, 5..8 = Play 1..4).
local A = {loop = true, n = 4, frames = table.concat{
  "\x00\x14\x00\x00\x00\x00\x64\x00\x00\x00",
  "\x00\x14\x00\x00\x00\x00\x00\x64\x00\x00",
  "\x00\x14\x00\x00\x00\x00\x00\x00\x64\x00",
  "\x00\x28\x19\x00\x00\x00\x00\x00\x00\x32",
}}

function A.play()
  A.stop()
  local i, t, due = 0, 0, 0
  local function show()
    local o = i * 10
    local hi, lo = A.frames:byte(o + 1, o + 2)
    due = due + (hi * 256 + lo) * 10
    for k = 1, 8 do led.set(k, A.frames:byte(o + 2 + k) / 100) end
  end
  show()
  A.timer = timer.every(10, function()
    t = t + 10
    if t < due then return end
    i = i + 1
    if i == A.n then
      if not A.loop then return A.stop() end
      i = 0
    end
    show()
  end)
end

function A.stop()
  if A.timer then timer.cancel(A.timer) end
  A.timer = nil
end

return A
