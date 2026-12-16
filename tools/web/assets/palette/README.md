<!-- SPDX-License-Identifier: Apache-2.0 -->
# Command palette

Framework-free ES modules, no dependencies. Reuse by copying this folder.

| File | Contents |
|---|---|
| `registry.mjs` | DOM-free: load, register, execute, `when`, argument checks, fuzzy match, recents, keybindings. Runs in node. |
| `palette.mjs` | The UI: `mountPalette()`, `confirmDialog()`, and the pure view model `rows()` / `press()`. |
| `palette.css` | Styles, all from theme variables with fallbacks. |
| `arg-vectors.json` | Argument validation vectors shared with the Python side. |
| `example.html` | Standalone demo with three commands. |

## Usage

```html
<link rel="stylesheet" href="palette/palette.css">
<script type="module">
import { createRegistry } from "./palette/registry.mjs";
import { mountPalette, confirmCommand } from "./palette/palette.mjs";

const reg = createRegistry({ confirm: confirmCommand });
await reg.load("../assets/commands.json", {
  page: "device",
  handlers: { spikeStep: ({ step }) => runStep(step) },   // run.browser.handler -> function
});
reg.setContext({ serial: "serial" in navigator });
reg.seal();                                                // later register() = third party
const palette = mountPalette(reg, { page: "device" });
palette.open();                                            // or Ctrl/Cmd+Shift+P, F1
</script>
```

Try it: `python3 -m http.server` at the repo root, then open
`/tools/web/assets/palette/example.html`.

## API

### registry.mjs

- `createRegistry({ confirm, storage = localStorage, platform, navigate }) -> reg`.
  `confirm(def, value, text) -> Promise<boolean>` is fixed at creation; `platform: "mac"` maps
  `mod` to Cmd.
- `reg.load(url | object, { page, handlers, host })`: built-in commands. A command whose
  `run.browser.page` is another page becomes "go there" (`../<page>/#palette=<id>`, preselected;
  the user still presses Enter). A host-only command (`run.host`) calls `host(def, args)`, after
  the device confirm; in the studio that runs it on the agent server (`/agent-api/run`). With no
  `host`, or when it returns null, it returns `{ copy: "sprl …" }` and the palette copies the CLI
  command.
- `reg.seal()`; `reg.register(def, handler) -> unregister`; `reg.unregister(id)`.
- `reg.setContext(patch)`, `reg.context()`.
- `reg.list(query) -> [{ def, enabled, reason, score, hits, source }]`.
- `reg.execute(id, args)`: `when` -> validate + defaults -> confirm (device) -> handler -> recent.
- `reg.keybindings()`, `reg.match(keyboardEvent) -> id | null`.
- Events (`EventTarget`): `register`, `unregister`, `context`, `execute`, `result`, `error`, `cancel`.

### palette.mjs

- `mountPalette(reg, { root = document.body, hotkeys = ["mod+shift+p", "f1"], platform, page, hostReady })
  -> { open(prefillId?), close(), destroy() }`. One `keydown` listener on `document`: the open
  keys, then command keybindings (skipped while any `<dialog>` is open; in inputs only `mod`
  bindings). A page loaded with `#palette=<id>` opens with that command preselected.
  `hostReady() -> boolean | Promise<boolean>` is asked on every open: while it is true, host-only
  commands are hinted "Run", else "Copy CLI command" (default: always false).
- `confirmDialog({ title, text, warning, typed, facts: [[label, value]], ok }, root) -> Promise<boolean>`.
  With `typed`, Confirm stays disabled until the input equals the word exactly (case-sensitive, no
  trimming). Escape or Cancel = false. Initial focus: the typed input, else Cancel.
- `confirmCommand(def, value, text)`: `confirmDialog` from a definition's `confirm`; pass it to
  `createRegistry`.
- Pure, no DOM (tested in node): `initial(list, extra)`, `rows(state)` (placeholder, status, step,
  error, options with highlight segments, hints, disabled reasons), `press(state, key) -> { st, act } | null`,
  `start(state, def)`, `typedOk(word, input)`, `keyLabel(spec, platform)`, `parseArg(schema, text)`.

Arguments: the palette asks for each `required` argument, one per step in the same input; the
others take their defaults. `enum` and `boolean` arguments list their values; numbers are checked
against `minimum`/`maximum` as you type.

## Command schema (commands.json, `schema_version: 1`)

| Key | Meaning |
|---|---|
| `id` | `area.verb`, lower case, dot separated. `sprl.` is reserved for built-ins, `mod.<name>.` for mods. |
| `title`, `category`, `summary`, `description` | Text shown in the palette and the CLI docs. |
| `effect` | `read`, `local` (host files or the sim, never the device), `device`, `destructive`. |
| `args` | JSON Schema object: `properties`, `required`, `default`, `enum`, `minimum`/`maximum`, `pattern`, ... |
| `confirm` | `{ text, facts, typed?, warning? }`; required for `device`, `typed` + `warning` required for `destructive`. `{arg}` in `text` is filled from the arguments. |
| `when` | Context keys, all must hold; `!key` negates; an unknown key is false. Disables, never protects. |
| `keybinding` | e.g. `mod+shift+l`; `mod` = Cmd on macOS, Ctrl elsewhere. |
| `run.browser` | `{ page, handler }`: the page function that runs it. |
| `run.cli` | `{ cmd, positional, yes? }`: the `sprl` command line. |
| `run.host` | The host can run it (`sprl …`). |
| `agent`, `agent_why` | `"deny"` only tightens the agent policy; `agent_why` (required with it) says why, for docs/CLI.md. |
| `examples`, `targets`, `result`, `exit_codes`, `dry_run`, `long_running`, `cancel` | Used by the CLI and the agent interface; the palette ignores them. |
| `parity_exempt` (top level) | Explicit exemptions from the browser/CLI parity check. |

## Safety rules

- `read` and `local` run directly. `device` always goes through `confirm`; no option skips it.
- `destructive` never runs from the browser registry: its browser route is a hand-off
  (`handoff:…`) that only navigates or focuses the page's own flow, and it has no CLI route from
  the registry. Agents need a typed confirmation word entered by a human.
- After `seal()`, third-party commands may only be `read` or `local`, cannot use `sprl.` ids, and
  cannot take a built-in keybinding.
- A URL never runs a command: `#palette=<id>` only preselects it.
- Recents store command ids only, never argument values.
- `palette.mjs` imports nothing but `registry.mjs`.

## Theme variables

`--surface`, `--ink`, `--accent-rgb`, `--shade-rgb`, `--light-rgb`, `--mono`, `--sheen`. Each has a
fallback in `palette.css`; set them on an ancestor to restyle. The open fade is turned off under
`prefers-reduced-motion`.

## Keyboard

| Key | Action |
|---|---|
| Ctrl/Cmd+Shift+P or F1 | Open |
| Up / Down | Move the active option; wraps |
| PageUp / PageDown | Move by 8 |
| Enter | Run, or accept this argument and go to the next |
| Escape | Back one step, else close |
| Backspace on an empty input | Back one step |
| Tab | Nothing; focus stays in the input |
| Home / End | Caret |

## Accessibility

Native `<dialog>` with `showModal()` (the page is inert behind it, focus returns to where it was
on close). The input is a `combobox` controlling a `listbox`; the active option is
`aria-activedescendant`, so focus stays in the input. Disabled commands stay listed with their
reason (`aria-describedby`). A `role="status"` region announces the command count, each argument
step and results.
