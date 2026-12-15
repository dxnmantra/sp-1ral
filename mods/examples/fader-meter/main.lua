-- SPDX-License-Identifier: Apache-2.0
-- fader-meter: each fader's level on its Play LED; its Track LED lights above 3/4.
local PEAK = 0.75

timer.every(50, function()
  for i = 1, 4 do
    local v = fader.get(i)
    led.set(4 + i, v)
    led.set(i, v > PEAK and 1 or 0)
  end
end)
