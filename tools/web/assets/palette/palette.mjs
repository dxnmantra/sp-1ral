// SPDX-License-Identifier: Apache-2.0
// Command palette UI for registry.mjs: a native <dialog> holding a combobox + listbox, one
// argument per step, and the confirm dialog (with the typed-word gate) a page passes to
// createRegistry. initial()/rows()/press() are pure and run in node; mountPalette() and
// confirmDialog() own the DOM. Safety lives in the registry: this file only collects input.
import { fuzzy, keyMatches, validate } from "./registry.mjs";

const PAGE = 8; // PageUp/PageDown step

/** Fresh state. list = reg.list(query) for the command step (the host refreshes it). */
export const initial = (list = [], extra = {}) =>
  ({ query: "", active: 0, list, cmd: null, keys: [], idx: 0, args: {}, msg: "", copy: "", page: "", platform: "", host: false, ...extra });

/** "mod+shift+p" -> "Ctrl+Shift+P" (Cmd on mac). */
export const keyLabel = (spec, platform = "") => spec.split("+")
  .map((p) => (p === "mod" ? (platform === "mac" ? "Cmd" : "Ctrl") : p.length === 1 ? p.toUpperCase() : p[0].toUpperCase() + p.slice(1)))
  .join("+");

/** label + hit indices -> [{ text, mark }] runs for <mark> highlights. */
export function segments(label, hits) {
  const set = new Set(hits), out = [];
  for (const [i, ch] of [...label].entries()) {
    const mark = set.has(i), last = out.at(-1);
    if (last && last.mark === mark) last.text += ch;
    else out.push({ text: ch, mark });
  }
  return out;
}

/** Text typed for one argument -> the JSON value validate() expects (undefined = nothing typed). */
export function parseArg(s, text) {
  if (text.trim() === "") return undefined;
  if (s.type === "integer" || s.type === "number") return Number.isNaN(Number(text)) ? text : Number(text);
  if (s.type === "array") return text.split(/[\s,]+/).filter(Boolean);
  return text;
}

const check = (def, k, v) =>
  validate({ type: "object", properties: { [k]: def.args.properties[k] }, required: [k] }, v === undefined ? {} : { [k]: v });

// host: an agent server answers, so run.host commands execute there (/agent-api/run)
function hint(def, page, platform, host) {
  if (def.keybinding) return keyLabel(def.keybinding, platform);
  const b = def.run?.browser;
  if (b && page && b.page !== page) return `Opens ${b.page}`;
  if (!b && def.run?.host) return host ? "Run" : "Copy CLI command";
  return "";
}

/**
 * The view model. -> { placeholder, status, step, error, options, active }
 * options: [{ key, value, label, segments, hint, effect, disabled, reason }]
 */
export function rows(st) {
  if (!st.cmd) {
    const options = st.list.map((x) => {
      let label = `${x.def.category || ""}: ${x.def.title}`, hits = x.hits; // same string reg.list() matched
      if (!x.def.category) [label, hits] = [x.def.title, hits.map((i) => i - 2).filter((i) => i >= 0)];
      return { key: x.def.id, value: x.def.id, label, segments: segments(label, hits), hint: hint(x.def, st.page, st.platform, st.host),
        effect: x.def.effect, disabled: !x.enabled, reason: x.enabled ? "" : x.reason };
    });
    const n = options.length;
    return { placeholder: "Type a command", step: "", error: "", options, active: n ? Math.min(st.active, n - 1) : -1,
      status: st.msg || (n ? `${n} command${n === 1 ? "" : "s"}` : "No matching commands") };
  }
  const k = st.keys[st.idx], s = st.cmd.args.properties[k];
  const choices = s.type === "boolean" ? [[true, "Yes"], [false, "No"]] : s.enum ? s.enum.map((v) => [v, String(v)]) : null;
  const options = [];
  let error = "";
  if (choices) {
    for (const [value, label] of choices) {
      const m = fuzzy(st.query, label);
      if (m) options.push({ key: label, value, label, segments: segments(label, m.hits), hint: "", effect: "", disabled: false, reason: "" });
    }
    if (!options.length) error = `${k}: not an allowed value`;
  } else if (st.query) error = check(st.cmd, k, parseArg(s, st.query)).error || "";
  const step = `${st.cmd.title}: ${k} (${st.idx + 1} of ${st.keys.length})`;
  return { placeholder: s.description || k, step, error, options, active: options.length ? Math.min(st.active, options.length - 1) : -1,
    status: st.msg || `${step}${s.description ? `: ${s.description}` : ""}` };
}

/** Pick a command: no required args -> run it; else the first argument step. -> { st, act } */
export function start(st, def) {
  const keys = def.args.required || [];
  if (!keys.length) return { st: { ...st, msg: "", copy: "" }, act: { run: def.id, args: {} } };
  return { st: { ...st, cmd: def, keys, idx: 0, args: {}, query: "", active: 0, msg: "", copy: "" }, act: null };
}

function back(st) {
  const base = { ...st, query: "", active: 0, msg: "", copy: "" };
  if (!st.cmd) return { st: base, act: null };
  if (st.idx === 0) return { st: { ...base, cmd: null, keys: [], args: {} }, act: null };
  const args = { ...st.args };
  delete args[st.keys[st.idx - 1]];
  return { st: { ...base, idx: st.idx - 1, args }, act: null };
}

function enter(st, v) {
  const to = (patch) => ({ st: { ...st, msg: "", copy: "", ...patch }, act: null });
  if (!st.cmd) {
    const o = v.options[v.active];
    if (!o) return to({});
    if (o.disabled) return to({ msg: `${o.label}: ${o.reason}` });
    return start(st, st.list.find((x) => x.def.id === o.key).def);
  }
  const k = st.keys[st.idx], s = st.cmd.args.properties[k];
  const raw = s.enum || s.type === "boolean" ? v.options[v.active]?.value : parseArg(s, st.query);
  const r = check(st.cmd, k, raw);
  if (!r.ok) return to({ msg: r.error });
  const args = { ...st.args, [k]: r.value[k] };
  if (st.idx + 1 < st.keys.length) return to({ args, idx: st.idx + 1, query: "", active: 0 });
  return { st: { ...st, args, msg: "", copy: "" }, act: { run: st.cmd.id, args } };
}

/**
 * One key in the input. -> { st, act } (act: null | "close" | { run, args }), or null when the
 * key is not the palette's (typing, Home/End, Backspace with text): let the input have it.
 */
export function press(st, key) {
  const v = rows(st), n = v.options.length;
  const to = (patch) => ({ st: { ...st, msg: "", copy: "", ...patch }, act: null });
  switch (key) {
    case "ArrowDown": return to(n ? { active: (v.active + 1) % n } : {});
    case "ArrowUp": return to(n ? { active: (v.active - 1 + n) % n } : {});
    case "PageDown": return to(n ? { active: Math.min(n - 1, v.active + PAGE) } : {});
    case "PageUp": return to(n ? { active: Math.max(0, v.active - PAGE) } : {});
    case "Tab": return { st, act: null }; // focus stays in the input
    case "Escape": return st.cmd ? back(st) : { st, act: "close" };
    case "Backspace": return st.query === "" && st.cmd ? back(st) : null;
    case "Enter": return enter(st, v);
    default: return null;
  }
}

/** The typed-word gate: exact, case-sensitive, no trimming. */
export const typedOk = (word, input) => typeof word === "string" && word.length > 0 && input === word;

// ---- DOM ----------------------------------------------------------------------------------------

const el = (tag, props = {}, ...kids) => {
  const e = Object.assign(document.createElement(tag), props);
  e.append(...kids);
  return e;
};

/**
 * Confirm dialog -> Promise<boolean | string>. With `typed`, Confirm stays disabled until the input
 * equals the word exactly, and a confirm resolves to what was typed (for a server that checks the
 * word itself). facts: [[label, value]] shown as a list. tier (a command effect: read, local, device, destructive)
 * adds class t-<tier>, which the stylesheet shows as lit lamps. Escape or Cancel = false.
 */
export function confirmDialog({ title = "Confirm", text = "", warning = "", typed = "", facts = [], ok = "Confirm", tier = "" } = {}, root = document.body) {
  return new Promise((resolve) => {
    const input = el("input", { autocomplete: "off", spellcheck: false, autocapitalize: "off" });
    const okBtn = el("button", { className: "pal-ok", value: "ok", textContent: ok, disabled: !!typed });
    const cancel = el("button", { type: "button", textContent: "Cancel" });
    const warn = el("p", { className: "pal-warn", id: "pal-c-warn", textContent: warning, hidden: !warning });
    const dl = el("dl", { className: "pal-facts", hidden: !facts.length },
      ...facts.flatMap(([k, val]) => [el("dt", { textContent: k }), el("dd", { textContent: String(val) })]));
    const gate = el("label", { className: "pal-typed", hidden: !typed }, "Type ", el("b", { textContent: typed }), " to confirm", input);
    const d = el("dialog", { className: "pal-confirm" },
      el("form", { method: "dialog" }, el("h2", { id: "pal-c-title", textContent: title }), el("p", { id: "pal-c-text", textContent: text }),
        warn, dl, gate, el("div", { className: "pal-actions" }, cancel, okBtn)));
    if (tier) d.classList.add(`t-${tier}`);
    d.setAttribute("aria-labelledby", "pal-c-title");
    d.setAttribute("aria-describedby", warning ? "pal-c-text pal-c-warn" : "pal-c-text");
    if (typed) input.addEventListener("input", () => { okBtn.disabled = !typedOk(typed, input.value); });
    cancel.addEventListener("click", () => d.close(""));
    d.addEventListener("close", () => {
      const yes = d.returnValue === "ok" && (!typed || typedOk(typed, input.value));
      d.remove();
      resolve(yes && typed ? input.value : yes);
    });
    root.append(d);
    d.showModal();
    (typed ? input : cancel).focus(); // the safe default
  });
}

/** The `confirm` for createRegistry: title, rendered text, warning + typed word from the definition. */
export const confirmCommand = (def, value, text) =>
  confirmDialog({ title: def.title, text, warning: def.confirm?.warning || "", typed: def.confirm?.typed || "", tier: def.effect || "" });

const editable = (t) => !!t && (t.isContentEditable || /^(INPUT|TEXTAREA|SELECT)$/.test(t.tagName));
const detectPlatform = () =>
  (/mac/i.test(globalThis.navigator?.userAgentData?.platform || globalThis.navigator?.platform || "") ? "mac" : "");

/**
 * mountPalette(reg, { root, hotkeys, platform, page, hostReady }) -> { open(prefillId?), close(), destroy() }.
 * hostReady() -> bool | Promise<bool>: does an agent server answer, to run run.host commands? Asked
 * on every open; their hint is "Run" while it does, "Copy CLI command" otherwise.
 * One keydown listener on document: the open keys, then command keybindings (skipped while a
 * <dialog> is open; in inputs only `mod` bindings). Opens on load for #palette=<id>, preselected.
 */
export function mountPalette(reg, { root = document.body, hotkeys = ["mod+shift+p", "f1"], platform = detectPlatform(), page = "",
  hostReady = () => false } = {}) {
  const input = el("input", { className: "pal-input", autocomplete: "off", spellcheck: false });
  for (const [k, v] of Object.entries({ role: "combobox", "aria-expanded": "true", "aria-controls": "pal-list",
    "aria-autocomplete": "list", "aria-describedby": "pal-err", "aria-label": "Command" })) input.setAttribute(k, v);
  const list = el("ul", { className: "pal-list", id: "pal-list" });
  list.setAttribute("role", "listbox");
  list.setAttribute("aria-label", "Commands");
  const stepEl = el("div", { className: "pal-step" });
  const err = el("p", { className: "pal-err", id: "pal-err" });
  const copyEl = el("code", { className: "pal-copy" });
  const status = el("div", { className: "pal-status" });
  status.setAttribute("role", "status");
  const dlg = el("dialog", { className: "pal" }, el("div", { className: "pal-box" }, stepEl, input, err, list, copyEl, status));
  dlg.setAttribute("aria-label", "Command palette");
  root.append(dlg);

  let host = false;
  const base = () => ({ page, platform, host });
  let st = initial([], base()), prev = null, running = false;

  function render() {
    const v = rows(st);
    input.placeholder = v.placeholder;
    if (input.value !== st.query) input.value = st.query;
    stepEl.hidden = !v.step;
    stepEl.textContent = v.step;
    list.replaceChildren(...v.options.map((o, i) => {
      const li = el("li", { id: `pal-opt-${i}`, className: `pal-opt${o.effect ? ` pal-${o.effect}` : ""}` },
        el("span", { className: "pal-label" }, ...o.segments.map((s) => (s.mark ? el("mark", { textContent: s.text }) : s.text))));
      li.setAttribute("role", "option");
      li.setAttribute("aria-selected", String(i === v.active));
      if (o.hint) li.append(el("span", { className: "pal-hint", textContent: o.hint }));
      if (o.disabled) {
        li.setAttribute("aria-disabled", "true");
        li.setAttribute("aria-describedby", `pal-why-${i}`);
        li.append(el("span", { className: "pal-why", id: `pal-why-${i}`, textContent: o.reason }));
      }
      li.addEventListener("click", () => { st = { ...st, active: i }; key("Enter"); input.focus(); });
      return li;
    }));
    list.hidden = !v.options.length;
    input.setAttribute("aria-expanded", String(v.options.length > 0));
    if (v.active >= 0) {
      input.setAttribute("aria-activedescendant", `pal-opt-${v.active}`);
      list.children[v.active].scrollIntoView?.({ block: "nearest" });
    } else input.removeAttribute("aria-activedescendant");
    err.textContent = v.error;
    copyEl.hidden = !st.copy;
    copyEl.textContent = st.copy;
    if (status.textContent !== v.status) status.textContent = v.status; // live region: changes only
  }

  const refresh = () => { if (!st.cmd) st = { ...st, list: reg.list(st.query) }; };

  function apply(r) {
    st = r.st;
    refresh();
    render();
    if (r.act === "close") close();
    else if (r.act?.run) run(r.act.run, r.act.args);
  }

  function key(k) {
    if (running && k === "Enter") return true;
    const r = press(st, k);
    if (r) apply(r);
    return !!r;
  }

  async function run(id, args) {
    running = true;
    st = { ...st, msg: "Running…" };
    render();
    let next = null;
    try {
      const r = (await reg.execute(id, args)) ?? {};
      if (r.canceled) next = { msg: "Canceled." };
      else if (r.copy) {
        let copied = true;
        try { await navigator.clipboard.writeText(r.copy); } catch { copied = false; }
        next = { msg: copied ? r.text || "Copied." : "Could not copy; select the command below.", copy: r.copy };
      } else if (r.text) next = { msg: r.text };
    } catch (e) {
      next = { msg: e.message };
    } finally {
      running = false;
    }
    if (!dlg.open) return;
    if (!next) return close();
    st = { ...initial(reg.list(""), base()), ...next };
    render();
  }

  function open(prefillId) {
    if (dlg.open) return input.focus();
    prev = document.activeElement;
    st = initial(reg.list(""), base());
    Promise.resolve().then(hostReady).then((ok) => {
      if (!!ok === host) return;
      host = !!ok;
      st = { ...st, host };
      if (dlg.open) render();
    }, () => {});
    if (prefillId) st.active = Math.max(0, st.list.findIndex((x) => x.def.id === prefillId));
    render();
    dlg.showModal();
    input.focus();
  }
  function close() { if (dlg.open) dlg.close(); }

  input.addEventListener("input", () => {
    st = { ...st, query: input.value, active: 0, msg: "", copy: "" };
    refresh();
    render();
  });
  input.addEventListener("keydown", (e) => {
    if (e.isComposing || e.ctrlKey || e.metaKey || e.altKey) return;
    if (key(e.key)) e.preventDefault();
  });
  dlg.addEventListener("click", (e) => { if (e.target === dlg) close(); }); // the backdrop
  dlg.addEventListener("close", () => { prev?.focus?.(); prev = null; });

  const onKey = (e) => {
    if (hotkeys.some((h) => keyMatches(h, e, platform))) {
      e.preventDefault(); // F1: also keeps the browser's help away
      if (![...document.querySelectorAll("dialog[open]")].some((d) => d !== dlg)) open();
      return;
    }
    if (document.querySelector("dialog[open]")) return;
    const id = reg.match(e);
    if (!id) return;
    if (editable(e.target) && !/(^|\+)mod\+/.test(reg.get(id).keybinding)) return;
    e.preventDefault();
    open(id);
    key("Enter");
  };
  document.addEventListener("keydown", onKey);

  const m = /^#palette=(.+)$/.exec(globalThis.location?.hash || "");
  if (m) open(decodeURIComponent(m[1])); // "go there": preselected, the user still presses Enter

  return {
    open, close,
    destroy() { document.removeEventListener("keydown", onKey); close(); dlg.remove(); },
  };
}
