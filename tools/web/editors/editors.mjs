// SPDX-License-Identifier: Apache-2.0
// Mod editors: pure logic (no DOM). Each export* returns the text of one file for a mod
// directory, which `sprl mod pack` packs as is (docs/CONTRACTS.md §9, D-041):
//   ledExport(design)   -> leds.lua      main.lua: assert(load(files["leds.lua"]))().play()
//   inputExport(map)    -> inputs.lua    main.lua: assert(load(files["inputs.lua"]))()({name = fn, ...})
//   manifestExport(m)   -> manifest.json
// The engine has no JSON parser, so data files are Lua chunks returning a table; mods read
// them with `assert(load(files[name]))()` (§9 mod API). Each export throws Error with every
// problem. Limits are set from the engine's 64 KiB heap: tests/sim/traces/mods/test_mod_traces.py
// loads both maximum exports in one mod. Tested by tools/web/test/run.mjs (golden files in
// tools/web/test/editors/).

export const API = 1;
export const PERMS = ["led", "input", "fader", "store"];
export const KEYS = ["track_1", "track_2", "track_3", "track_4", "play", "fn"]; // input.on keys
export const FRAMES_MAX = 128; // 10 bytes a frame in one string; heap-tested with MAPS_MAX
export const MAPS_MAX = 16; // both maxima together: about 48 KiB of the 64 KiB heap on the sim (D-041)
// Function held long-delay-ms (sdk/boards/teenageengineering/sp1/sp1.dts function_longpress,
// 3000) powers off. A Function long press must end MARGIN before it, so its action runs well
// clear of the power-off (50 ticks; a store.put may still be lost: store writes once a second).
export const FN_HOLD_MS = 3000;
export const FN_MARGIN_MS = 500;
export const FN_LONG_MAX = FN_HOLD_MS - FN_MARGIN_MS;

const LUA_KEYWORDS = new Set(("and break do else elseif end false for function goto if in local nil not or " +
  "repeat return then true until while").split(" "));
const utf8 = (s) => new TextEncoder().encode(s).length;
const loneSurrogate = /[\uD800-\uDBFF](?![\uDC00-\uDFFF])|(?<![\uD800-\uDBFF])[\uDC00-\uDFFF]/;
const isInt = (v, lo, hi) => Number.isInteger(v) && v >= lo && v <= hi;
const isNum = (v, lo, hi) => typeof v === "number" && v >= lo && v <= hi;
const fail = (errs) => { if (errs.length) throw new Error(errs.join("\n")); };
const num = (v) => String(Math.round(v * 100) / 100); // fader bounds: 2 decimals, Lua literal
/** Action names: plain Lua identifiers (so `name = function` works in main.lua), not keywords. */
export const isAction = (s) => typeof s === "string" && /^[A-Za-z_][A-Za-z0-9_]{0,31}$/.test(s) && !LUA_KEYWORDS.has(s);

// ---- LED designer ---------------------------------------------------------------------------
/** Problems with an LED design {loop, frames: [{ms, duty: [8 x 0..1]}]}; [] if none. */
export function ledCheck(d) {
  const e = [];
  if (!d || typeof d.loop !== "boolean" || !Array.isArray(d.frames)) return ["design: want {loop, frames}"];
  if (!isInt(d.frames.length, 1, FRAMES_MAX)) e.push(`frames: want 1..${FRAMES_MAX}`);
  d.frames.forEach((f, i) => {
    if (!f || !isInt(f.ms, 10, 60000) || f.ms % 10) e.push(`frame ${i + 1}: ms must be 10..60000 in steps of 10 (one tick)`);
    if (!f || !Array.isArray(f.duty) || f.duty.length !== 8 || !f.duty.every((v) => isNum(v, 0, 1)))
      e.push(`frame ${i + 1}: duty must be 8 numbers 0..1`);
  });
  return e;
}

/** Frame index shown at time t (ms) since playback start; -1 once a non-looping design ends. */
export function ledFrameAt(d, t) {
  const total = d.frames.reduce((s, f) => s + f.ms, 0);
  if (t >= total && !d.loop) return -1;
  t %= total;
  for (let i = 0; i < d.frames.length; i++) if ((t -= d.frames[i].ms) < 0) return i;
  return 0;
}

// One timer.every(10) steps on absolute due times: no drift against the preview, one timer.
const LED_PLAYER = `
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
`;

const hex = (b) => "\\x" + b.toString(16).padStart(2, "0");

export function ledExport(d) {
  fail(ledCheck(d));
  const rows = d.frames.map((f) => {
    const b = [f.ms / 10 >> 8, f.ms / 10 & 255, ...f.duty.map((v) => Math.round(v * 100))];
    return `  "${b.map(hex).join("")}",`;
  });
  return `-- leds.lua: LED animation from the sp-1ral LED designer (tools/web/editors/led.html).
-- main.lua (permission "led"): local anim = assert(load(files["leds.lua"]))(); anim.play()
-- play() (re)starts at frame 1, stop() ends it; uses one timer while playing.
-- A frame is 10 bytes: ms / 10 (2 bytes, high first), then duty x 100 of LED 1..8
-- (LED 1..4 = Track 1..4, 5..8 = Play 1..4).
local A = {loop = ${d.loop}, n = ${d.frames.length}, frames = table.concat{
${rows.join("\n")}
}}
${LED_PLAYER}`;
}

// ---- input mapper ---------------------------------------------------------------------------
/**
 * Problems with an input map {keys: [{keys: [..], on: "press"|"release"|"long", ms, action}],
 * faders: [{fader: 1..4, lo, hi, action}]}; [] if none. Refused: Track 1 + Track 4 together
 * and long Function presses near the power-off hold (the safety kit acts on both whatever a
 * mod does; this is a usability guard, not a safety boundary), and Play with a Track key
 * (one ADC ladder: it cannot report Play together with a Track key, sp1.dts adc_keys_track).
 */
export function inputCheck(m) {
  const e = [];
  if (!m || !Array.isArray(m.keys) || !Array.isArray(m.faders)) return ["map: want {keys, faders}"];
  if (m.keys.length + m.faders.length > MAPS_MAX) e.push(`at most ${MAPS_MAX} mappings`);
  m.keys.forEach((k, i) => {
    const n = `key mapping ${i + 1}`;
    const ks = Array.isArray(k?.keys) ? k.keys : [];
    if (!ks.length || ks.length > 4 || new Set(ks).size !== ks.length || !ks.every((x) => KEYS.includes(x)))
      e.push(`${n}: keys must be 1..4 different keys from ${KEYS.join(", ")}`);
    if (ks.includes("track_1") && ks.includes("track_4"))
      e.push(`${n}: Track 1 + Track 4 is the safety kit's exit gesture and cannot be mapped`);
    if (ks.includes("play") && ks.some((x) => x.startsWith("track_")))
      e.push(`${n}: Play and the Track keys share one resistor ladder, which cannot report Play together with a Track key`);
    if (!["press", "release", "long"].includes(k?.on)) e.push(`${n}: on must be press, release or long`);
    if (k?.on === "release" && ks.length !== 1) e.push(`${n}: release works on a single key only`);
    if (k?.on === "long" && !isInt(k.ms, 100, 10000)) e.push(`${n}: long press ms must be a whole 100..10000`);
    if (k?.on === "long" && ks.includes("fn") && k.ms > FN_LONG_MAX)
      e.push(`${n}: Function held ${FN_HOLD_MS / 1000} s powers off; a Function long press may be at most ${FN_LONG_MAX} ms`);
    if (!isAction(k?.action)) e.push(`${n}: action must be a Lua name (letters, digits, _; not a keyword)`);
  });
  m.faders.forEach((f, i) => {
    const n = `fader mapping ${i + 1}`;
    if (!isInt(f?.fader, 1, 4)) e.push(`${n}: fader must be 1..4`);
    if (!isNum(f?.lo, 0, 1) || !isNum(f?.hi, 0, 1) || f.lo > f.hi) e.push(`${n}: want 0 <= lo <= hi <= 1`);
    if (!isAction(f?.action)) e.push(`${n}: action must be a Lua name (letters, digits, _; not a keyword)`);
  });
  return e;
}

/** Advice that does not block export: mappings that also fire on the exit gesture. */
export function inputWarnings(m) {
  return (m?.keys || []).flatMap((k, i) => {
    const ks = Array.isArray(k?.keys) ? k.keys : [];
    return ks.length === 1 && (ks[0] === "track_1" || ks[0] === "track_4")
      ? [`key mapping ${i + 1}: ${ks[0].replace("_", " ")} alone also fires when the user holds Track 1 + Track 4 to leave`]
      : [];
  });
}

/** Permissions a mod needs for this map. */
export const inputPerms = (m) => (m.faders.length ? ["input", "fader"] : ["input"]);

// One shared 10 ms poller (long presses + faders), one input.on per mapped key.
const INPUT_RUNTIME = `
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
`;

export function inputExport(m) {
  fail(inputCheck(m));
  const q = (s) => JSON.stringify(s); // names are [A-Za-z0-9_]: a JSON string is a Lua string
  const keys = m.keys.map((k) => `  {on = ${q(k.on)}, ms = ${k.on === "long" ? k.ms : 0}, action = ${q(k.action)}, ${k.keys.map(q).join(", ")}},`);
  const fads = m.faders.map((f) => `  {fader = ${f.fader}, lo = ${num(f.lo)}, hi = ${num(f.hi)}, action = ${q(f.action)}},`);
  const poll = m.faders.length > 0 || m.keys.some((k) => k.on === "long");
  return `-- inputs.lua: input map from the sp-1ral input mapper (tools/web/editors/input.html).
-- main.lua (permissions ${inputPerms(m).map(q).join(", ")}):
--   assert(load(files["inputs.lua"]))()({name = function(v) ... end, ...})
-- It owns input.on for the keys below (an input.on of the same key in main.lua replaces the
-- mapping). Call the returned function once; a later call only swaps the actions table.
-- press/long fire when all keys of a mapping are held; release on a single key's release;
-- a fader mapping fires with the value when the fader enters [lo, hi] (checked every 50 ms).
-- Timers: one 10 ms poller if there are long presses or faders, else none.
-- The safety kit acts on Track 1 + Track 4 (exit) and Function held 3 s whatever a mod does;
-- a mapping on Track 1 or Track 4 alone also fires when the user leaves.
local keys = {
${keys.join("\n")}
}
local faders = {
${fads.join("\n")}
}
local poll = ${poll}
${INPUT_RUNTIME}`;
}

// ---- manifest -------------------------------------------------------------------------------
/** Problems with a manifest against CONTRACTS §9; [] if none. */
export function manifestCheck(m) {
  const e = [];
  const want = ["name", "version", "author", "api", "icon", "permissions"];
  if (!m || typeof m !== "object") return ["manifest: want an object"];
  const keys = Object.keys(m);
  if (keys.length !== want.length || !want.every((k) => keys.includes(k))) e.push(`keys must be exactly ${want.join(", ")}`);
  for (const [k, max] of [["name", 31], ["version", 15], ["author", 63]]) {
    const v = m[k];
    if (typeof v !== "string" || !v || v.includes("\0") || loneSurrogate.test(v) || utf8(v) > max)
      e.push(`${k}: 1..${max} UTF-8 bytes (no NUL, no broken characters)`);
  }
  if (m.api !== API) e.push(`api must be ${API}`);
  if (!isInt(m.icon, 0, 255)) e.push("icon: 0..255 (bit 0..3 = Track 1..4, bit 4..7 = Play 1..4)");
  const p = m.permissions;
  if (!Array.isArray(p) || new Set(p).size !== p.length || !p.every((x) => PERMS.includes(x)))
    e.push(`permissions: unique entries from ${PERMS.join(", ")}`);
  return e;
}

export function manifestExport(m) {
  fail(manifestCheck(m));
  const { name, version, author, api, icon, permissions } = m; // the examples' key order
  return JSON.stringify({ name, version, author, api, icon, permissions }, null, 2) + "\n";
}

/** Icon bitmask <-> 8 booleans (LED 1..8 = Track 1..4, Play 1..4 = bit 0..7). */
export const iconBits = (icon) => Array.from({ length: 8 }, (_, i) => !!(icon >> i & 1));
export const iconValue = (bits) => bits.reduce((v, b, i) => v | (b ? 1 << i : 0), 0);
