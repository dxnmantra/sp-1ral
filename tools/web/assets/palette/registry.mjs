// SPDX-License-Identifier: Apache-2.0
// Command registry for the palette: DOM-free, runs in node and the browser. No imports.
// Reads the same commands.json as tools/sprl_commands.py; validate() and toArgv() mirror it
// (arg-vectors.json pins both). execute() never skips the confirm for device commands, and
// destructive commands can only hand off (navigate/focus) in the browser.

export const EFFECTS = ["read", "local", "device", "destructive"];
const ID_RE = /^[a-z][a-z0-9]*(\.[a-z][a-z0-9-]*)+$/;
const RECENT_KEY = "sprl.palette.recent";
const RECENT_MAX = 8;

// ---- argument validation (same subset and messages as sprl_commands.validate) ---------------

const isInt = (v) => typeof v === "number" && Number.isInteger(v);

function one(name, s, v) {
  const t = s.type;
  if (t === "array") {
    if (!Array.isArray(v)) return [null, `${name}: want array`];
    const out = [];
    for (const [i, x] of v.entries()) {
      const [y, err] = one(`${name}[${i}]`, s.items || {}, x);
      if (err) return [null, err];
      out.push(y);
    }
    return [out, null];
  }
  if (t === "string" && typeof v !== "string") return [null, `${name}: want string`];
  if (t === "integer" && !isInt(v)) return [null, `${name}: want integer`];
  if (t === "number" && (typeof v !== "number" || !Number.isFinite(v))) return [null, `${name}: want number`];
  if (t === "boolean" && typeof v !== "boolean") return [null, `${name}: want boolean`];
  if (s.enum && !s.enum.includes(v)) return [null, `${name}: not an allowed value`];
  if ("minimum" in s && v < s.minimum) return [null, `${name}: below ${s.minimum}`];
  if ("maximum" in s && v > s.maximum) return [null, `${name}: above ${s.maximum}`];
  if ("minLength" in s && v.length < s.minLength) return [null, `${name}: too short`];
  if ("maxLength" in s && v.length > s.maxLength) return [null, `${name}: too long`];
  if ("pattern" in s && !new RegExp(s.pattern, "u").test(v)) return [null, `${name}: does not match ${s.pattern}`];
  return [v, null];
}

/** -> { ok: true, value } (defaults filled in) | { ok: false, error } */
export function validate(schema, args) {
  if (args === null || typeof args !== "object" || Array.isArray(args)) return { ok: false, error: "args: want an object" };
  const props = schema.properties || {};
  for (const k of Object.keys(args)) if (!Object.hasOwn(props, k)) return { ok: false, error: `${k}: unknown argument` };
  const value = {};
  for (const [k, s] of Object.entries(props)) {
    if (Object.hasOwn(args, k)) {
      const [v, error] = one(k, s, args[k]);
      if (error) return { ok: false, error };
      value[k] = v;
    } else if ((schema.required || []).includes(k)) return { ok: false, error: `${k}: required` };
    else if ("default" in s) value[k] = s.default;
  }
  return { ok: true, value };
}

/** `sprl` argv (without "sprl"), as sprl_commands.to_argv. Throws for destructive. */
export function toArgv(def, args, { yes = false } = {}) {
  if (def.effect === "destructive") throw new Error(`${def.id} is destructive: no CLI route from the registry`);
  if (!def.run.cli) throw new Error(`${def.id} has no CLI route`);
  const r = validate(def.args, args);
  if (!r.ok) throw new Error(r.error);
  const cli = def.run.cli, pos = cli.positional || [];
  const given = (k) => Object.hasOwn(args, k);
  const argv = [...cli.cmd];
  for (const k of pos) if (given(k)) argv.push(...[r.value[k]].flat().map(String));
  for (const k of Object.keys(def.args.properties || {})) {
    if (pos.includes(k) || !given(k)) continue;
    const v = r.value[k], flag = "--" + k.replaceAll("_", "-");
    if (v === true) argv.push(flag);
    else if (Array.isArray(v)) argv.push(...v.map((x) => `${flag}=${x}`));
    else if (v !== false) argv.push(`${flag}=${v}`);
  }
  if (yes && def.effect === "device" && cli.yes) argv.push(cli.yes);
  return argv;
}

/** allow | approve | typed-approval | deny. `agent: "deny"` only tightens. */
export const agentPolicy = (def, defaults) => (def.agent === "deny" ? "deny" : defaults[def.effect]);

/** { enabled, reason }: AND of context keys, "!" negates, unknown key = false. Not a safety control. */
export function whenOk(def, ctx) {
  for (const k of def.when || []) {
    const neg = k.startsWith("!"), key = neg ? k.slice(1) : k;
    if (neg ? ctx[key] : !ctx[key]) return { enabled: false, reason: neg ? `not while ${key}` : `needs ${key}` };
  }
  return { enabled: true, reason: "" };
}

/** Fill {arg} placeholders from validated args. */
export const render = (text, value) => text.replace(/\{(\w+)\}/g, (m, k) => (k in value ? String(value[k]) : m));

// ---- fuzzy match ------------------------------------------------------------------------------

/** Case-insensitive subsequence. -> { score, hits } | null. Word starts and runs score higher. */
export function fuzzy(query, text) {
  const q = query.toLowerCase(), t = text.toLowerCase();
  if (!q) return { score: 0, hits: [] };
  let best = null;
  // greedy from every place the first character occurs; keep the best (O(n*m), n ~ 60)
  for (let from = t.indexOf(q[0]); from >= 0; from = t.indexOf(q[0], from + 1)) {
    const hits = [];
    let score = 0, prev = -2, i = from;
    for (let j = 0; j < q.length; j++, i++) {
      while (i < t.length && t[i] !== q[j]) i++;
      if (i === t.length) break;
      const start = i === 0 || /[\s.:_\-/]/.test(t[i - 1]);
      score += 1 + (start ? 3 : 0) + (i === prev + 1 ? 2 : 0) - Math.min(i - prev - 1, 3) * 0.25;
      hits.push(i);
      prev = i;
    }
    if (hits.length === q.length && (!best || score > best.score)) best = { score, hits };
  }
  return best;
}

// ---- keybindings ------------------------------------------------------------------------------

/** "mod+shift+p" -> { ctrl, meta, alt, shift, key } for the platform ("mac" maps mod to meta). */
export function parseKey(spec, platform = "") {
  const parts = spec.toLowerCase().split("+");
  const k = { ctrl: false, meta: false, alt: false, shift: false, key: parts.pop() };
  for (const p of parts) {
    if (p === "mod") k[platform === "mac" ? "meta" : "ctrl"] = true;
    else if (p === "cmd" || p === "meta") k.meta = true;
    else if (p in k) k[p] = true;
    else throw new Error(`bad key spec ${spec}`);
  }
  return k;
}

export function keyMatches(spec, ev, platform = "") {
  const k = parseKey(spec, platform);
  return k.key === String(ev.key).toLowerCase() && k.ctrl === !!ev.ctrlKey && k.meta === !!ev.metaKey &&
    k.alt === !!ev.altKey && k.shift === !!ev.shiftKey;
}

// ---- registry ---------------------------------------------------------------------------------

/** Problems in one definition (shape and safety only; the Python lint is the full check). */
export function defProblems(def, contexts = {}) {
  const p = [];
  if (typeof def.id !== "string" || def.id.length > 128 || !ID_RE.test(def.id)) p.push(`bad id ${def.id}`);
  if (!EFFECTS.includes(def.effect)) p.push(`${def.id}: effect ${def.effect}`);
  if (!def.title) p.push(`${def.id}: no title`);
  if (def.args?.type !== "object") p.push(`${def.id}: args must be an object schema`);
  if ((def.effect === "device" || def.effect === "destructive") && !def.confirm?.text) p.push(`${def.id}: needs confirm.text`);
  if (def.effect === "destructive" && !(def.confirm?.typed && def.confirm?.warning)) p.push(`${def.id}: needs confirm.typed + warning`);
  for (const w of def.when || []) if (!Object.hasOwn(contexts, w.replace(/^!/, ""))) p.push(`${def.id}: unknown context ${w}`);
  return p;
}

/**
 * createRegistry({ confirm, storage, platform, navigate }).
 * confirm(def, value, text) -> Promise<boolean>: the page's dialog (fixed at creation).
 * navigate(url): "go there" for built-ins of another page (default: location.assign).
 */
export function createRegistry({ confirm, storage = globalThis.localStorage, platform = "",
  navigate = (url) => globalThis.location.assign(url) } = {}) {
  if (typeof confirm !== "function") throw new Error("createRegistry needs confirm()");
  const reg = new EventTarget();
  const cmds = new Map(); // id -> { def, handler, source }
  let doc = { contexts: {}, agent_defaults: {} }, ctx = {}, sealed = false;
  const emit = (type, detail) => reg.dispatchEvent(new CustomEvent(type, { detail }));

  function add(def, handler, source) {
    if (cmds.has(def.id)) throw new Error(`${def.id} is already registered`);
    if (def.keybinding) {
      const taken = [...cmds.values()].find((c) => c.def.keybinding === def.keybinding);
      if (taken && source === "ext") {
        console.warn(`${def.id}: keybinding ${def.keybinding} belongs to ${taken.def.id}; dropped`);
        def = { ...def, keybinding: undefined };
      } else if (taken) throw new Error(`${def.id}: keybinding ${def.keybinding} already taken`);
    }
    cmds.set(def.id, { def, handler, source });
    emit("register", { id: def.id, source });
    return () => reg.unregister(def.id);
  }

  /** Built-ins. handlers: run.browser.handler name -> page function. host(def, args) -> result |
   *  null: runs a run.host command (after the device confirm); null = no host route, copy the CLI. */
  reg.load = async (src, { page = "", handlers = {}, host = null } = {}) => {
    if (sealed) throw new Error("registry is sealed");
    doc = typeof src === "string" ? await (await fetch(src)).json() : src;
    if (doc.schema_version !== 1) throw new Error(`commands: schema_version ${doc.schema_version}, want 1`);
    const problems = doc.commands.flatMap((d) => defProblems(d, doc.contexts));
    if (problems.length) throw new Error(problems.join("\n"));
    for (const def of doc.commands) add(def, builtinHandler(def, page, handlers, host), "builtin");
  };

  function builtinHandler(def, page, handlers, host) {
    const b = def.run.browser;
    if (b && (b.page === page || b.page === "*")) return handlers[b.handler] || null; // null = not wired here: unavailable
    if (b) return () => navigate(`../${b.page}/#palette=${encodeURIComponent(def.id)}`);
    if (def.effect === "destructive") return null;
    const copy = (value, args) => ({ ok: true, copy: "sprl " + toArgv(def, args).join(" "),
      text: "Copied the CLI command; run it in a terminal." });
    if (!host || !def.run.host) return copy;
    return async (value, args) => (await host(def, args)) ?? copy(value, args);
  }

  reg.seal = () => { sealed = true; };
  reg.sealed = () => sealed;

  /** Page commands before seal(); third-party (source "ext") after it. */
  reg.register = (def, handler) => {
    const p = defProblems(def, doc.contexts);
    if (p.length) throw new Error(p.join("\n"));
    if (typeof handler !== "function") throw new Error(`${def.id}: handler must be a function`);
    if (sealed) {
      if (def.id.startsWith("sprl.")) throw new Error(`${def.id}: "sprl." ids are reserved for built-ins`);
      if (def.effect !== "read" && def.effect !== "local")
        throw new Error(`${def.id}: only read/local commands can be added after seal (got ${def.effect})`);
      if (def.id.startsWith("mod.") && !/^mod\.[a-z][a-z0-9_-]*\.[a-z]/.test(def.id))
        throw new Error(`${def.id}: mod commands are mod.<name>.<command>`);
    }
    return add(def, handler, sealed ? "ext" : "builtin");
  };

  reg.unregister = (id) => {
    if (cmds.delete(id)) emit("unregister", { id });
  };

  reg.get = (id) => cmds.get(id)?.def;
  reg.document = () => doc;
  reg.agentPolicy = (id) => agentPolicy(cmds.get(id).def, doc.agent_defaults);

  reg.setContext = (patch) => { ctx = { ...ctx, ...patch }; emit("context", { ...ctx }); };
  reg.context = () => ({ ...ctx });

  // recents: ids only, newest first, at most 8
  const recents = () => {
    try { return JSON.parse(storage?.getItem(RECENT_KEY) || "[]").filter((x) => typeof x === "string"); } catch { return []; }
  };
  const pushRecent = (id) => {
    try { storage?.setItem(RECENT_KEY, JSON.stringify([id, ...recents().filter((x) => x !== id)].slice(0, RECENT_MAX))); } catch { /* private mode */ }
  };
  reg.recents = recents;

  const state = (c) => (c.handler ? whenOk(c.def, ctx) : { enabled: false, reason: "not available on this page" });

  /** [{ def, enabled, reason, score, hits, source }]; empty query = recents first, then category/title. */
  reg.list = (query = "") => {
    const rec = recents(), out = [];
    for (const c of cmds.values()) {
      const label = `${c.def.category || ""}: ${c.def.title}`;
      let m = fuzzy(query, label);
      const byId = query ? fuzzy(query, c.def.id) : null;
      if (!m && byId) m = { score: byId.score - 1, hits: [] };
      if (!m) continue;
      const r = rec.indexOf(c.def.id);
      out.push({ def: c.def, ...state(c), score: m.score + (r >= 0 ? 0.5 : 0), hits: m.hits, recent: r, source: c.source });
    }
    if (!query) {
      const rank = (x) => (x.recent >= 0 ? x.recent : RECENT_MAX);
      return out.sort((a, b) => rank(a) - rank(b) || `${a.def.category}${a.def.title}`.localeCompare(`${b.def.category}${b.def.title}`));
    }
    return out.sort((a, b) => b.score - a.score || a.def.title.localeCompare(b.def.title));
  };

  /** when -> validate (+defaults) -> confirm (device) -> handler -> recent -> result | error | cancel. */
  reg.execute = async (id, args = {}) => {
    const c = cmds.get(id);
    if (!c) throw new Error(`no command ${id}`);
    const { def } = c, st = state(c);
    if (!st.enabled) throw new Error(`${id}: ${st.reason}`);
    const v = validate(def.args, args);
    if (!v.ok) throw new Error(`${id}: ${v.error}`);
    if (def.effect === "destructive" && !def.run?.browser?.handler?.startsWith("handoff:"))
      throw new Error(`${id}: destructive commands only hand off in the browser`);
    emit("execute", { id });
    if (def.effect === "device" && !await confirm(def, v.value, render(def.confirm.text, v.value))) {
      emit("cancel", { id });
      return { ok: false, canceled: true };
    }
    try {
      const result = (await c.handler(v.value, args)) ?? { ok: true };
      pushRecent(id);
      emit("result", { id, result });
      return result;
    } catch (error) {
      emit("error", { id, error });
      throw error;
    }
  };

  reg.keybindings = () => [...cmds.values()].filter((c) => c.def.keybinding).map((c) => ({ id: c.def.id, key: c.def.keybinding }));
  reg.match = (ev) => reg.keybindings().find((b) => keyMatches(b.key, ev, platform))?.id ?? null;

  return reg;
}
