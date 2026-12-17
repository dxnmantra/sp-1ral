# Mod API reference (api 1)

What a mod's `main.lua` can call in `apps/engine` (Lua 5.4, `LUA_32BITS`: integers are int32,
numbers are float). The contract and the limits are in docs/CONTRACTS.md §9; the code is
`apps/engine/src/lmod.c`. `tools/tests/test_mod_api_doc.py` fails when this page and `lmod.c`
disagree on a function or a global. Mods are trusted content: the engine bounds CPU per tick,
memory and the library surface, but does not isolate a mod yet (§9).

## Globals

Kept from Lua (the rest of the base library is removed):
`assert` `error` `getmetatable` `ipairs` `next` `pairs` `rawequal` `rawlen` `rawget` `rawset` `select` `setmetatable` `tonumber` `tostring` `type` `_G` `_VERSION` `string` `table` `math` `utf8`

- `string` without `string.dump`.
- Size caps (§9) on: `string.rep` `string.find` `string.match` `string.gmatch` `string.gsub` `table.concat` `table.move`
- `setmetatable` refuses a metatable with a `__gc` key.
- Not there: `io` `os` `debug` `package` `require` `dofile` `loadfile` `print` `warn` `coroutine`.
- `files`: table of the mod's data files, name -> content (string). `main.lua` is not in it.
- `led`, `input`, `fader`, `store` exist only with the manifest permission of the same name;
  `timer` always.

## Functions

| Call | Permission | Effect |
|---|---|---|
| `pcall(f, ...)` | - | as Lua, but a budget overrun is rethrown, never caught |
| `xpcall(f, h, ...)` | - | as Lua; after an overrun `h` is skipped and the overrun rethrown |
| `load(text [, name [, mode [, env]]])` | - | compiles Lua text only (a string; binary chunks refused, `mode` ignored); costs bytes/16 budget units |
| `collectgarbage("count")` | - | heap in use, KiB; any other option is an error |
| `log(...)` | - | one log line `mod: ...`, arguments `tostring`ed and joined by spaces, cut at 120 chars |
| `led.set(i, duty)` | `led` | LED i = 1..8 (Track 1..4, then Play 1..4 top to bottom) to duty 0..1 (clamped) |
| `led.fade(i, duty, ms)` | `led` | linear fade to duty over ms = 0..60000, in 10 ms steps |
| `input.on(key, fn)` | `input` | key = `track_1`..`track_4`, `play`, `fn`; `fn(down)` on press (true) and release (false); `nil` removes it |
| `fader.get(i)` | `fader` | fader i = 1..4 as 0..1 |
| `timer.every(ms, fn)` | - | calls `fn()` every ms (1..86,400,000); returns an id; at most 16 timers |
| `timer.after(ms, fn)` | - | calls `fn()` once after ms; returns an id |
| `timer.cancel(id)` | - | stops a timer; a stale id never cancels a later timer |
| `store.get(key)` | `store` | the value for key (1..11 bytes): integer, string or nil; a store belongs to the mod's name, so a different mod put into the slot starts empty |
| `store.put(key, v)` | `store` | v = integer, string of at most 18 bytes, or nil (delete); 15 keys; written to eMMC at most once a second |

Timers fire on the first 10 ms tick at or after their due time. Everything a mod does in a
tick shares 5,000 budget units (one per VM instruction, more for patterns and `load`); an
overrun stops the mod.

## Data files and the editors

`files[name]` is a string. The engine has no JSON parser, so the browser editors
(`tools/web/editors/`) export data as Lua chunks that return a table:

```lua
local anim = assert(load(files["leds.lua"]))()   -- LED designer: anim.play(), anim.stop()
assert(load(files["inputs.lua"]))()({            -- input mapper: named actions
  next = function() anim.play() end,
})
```

`load` returns `nil` and a message on failure (for example `not enough memory`), so wrap it
in `assert`: the mod then stops with that message instead of `attempt to call a nil value`.

- `leds.lua`: `play()` (re)starts at frame 1 and stops a running playback first; `stop()` ends
  it. One `timer.every(10)` while playing; frames are kept as one 10-byte-per-frame string.
- `inputs.lua`: the returned function takes the actions table; call it once (a second call
  only swaps the actions). It calls `input.on` for every key it maps, so it owns those keys: an
  `input.on` of the same key in `main.lua` (before or after) replaces one side. One
  `timer.every(10)` if the map has long presses or faders, else none.
- The editors' limits (128 frames, 16 mappings) are tested together in one mod on the engine
  sim (`tests/sim/traces/mods/test_mod_traces.py`), heap included.

## Safety kit

Under every mod: Track 1 + Track 4 held = back to the launcher; Function held 3 s = power off.
The kit acts on them through its own input callback, whatever the mod's Lua does, as long as
the engine and the kit's input path still run. A mod stuck in a loop is stopped by the
engine's budget; if the device ever stops responding to any key, hold Function until it
restarts (up to ~13 s) into the launcher's safe menu. A mod's handlers still see the keys (a handler on Track 1 or Track 4 alone also runs when the user leaves). The
input mapper refuses mappings on these gestures, Function long presses over 2.5 s, and Play
with a Track key; that is a usability guard (actions that race a gesture, or can never
fire), not a safety boundary.
