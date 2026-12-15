-- SPDX-License-Identifier: Apache-2.0
-- blink: Play 1 LED, 250 ms on / 250 ms off.
-- LEDs 1..4 = Track 1..4, 5..8 = Play 1..4; duty 0..1.
local on = false

timer.every(250, function()
  on = not on
  led.set(5, on and 0.5 or 0)
end)

log("blink started")
