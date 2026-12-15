-- SPDX-License-Identifier: Apache-2.0
-- button-piano (LEDs only, no audio yet): a Track key lights its LED while held and
-- fades it out over RELEASE_MS after release; Play flashes the four Play LEDs.
-- Hold Track 1 + Track 4 to leave (the safety kit's exit gesture).
local RELEASE_MS = 300
local FLASH_MS = 200
local held = {}
local notes = 0

local function key(i)
  return function(down)
    held[i] = down or nil
    if down then
      notes = notes + 1
      led.set(i, 1)
    else
      led.fade(i, 0, RELEASE_MS)
    end
  end
end

for i = 1, 4 do
  input.on("track_" .. i, key(i))
end

local function flash()
  for i = 5, 8 do
    led.set(i, 1)
    led.fade(i, 0, FLASH_MS)
  end
end

input.on("play", function(down)
  if down then
    flash()
  end
end)

-- Function (short press) logs how many notes were played.
input.on("fn", function(down)
  if down then
    local n = 0
    for _ in pairs(held) do
      n = n + 1
    end
    log(string.format("notes played: %d, keys held: %d", notes, n))
  end
end)

log("button-piano ready")
