// SPDX-License-Identifier: Apache-2.0
// Tests for tools/web/assets/palette/registry.mjs + commands.json. Node built-ins only; no build
// output, no hardware, no browser. Python (the workspace .venv, else python3) for the
// cross-language argv check.
//   node tools/web/test/palette.mjs
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import * as R from "../assets/palette/registry.mjs";
import * as P from "../assets/palette/palette.mjs";
import { STEPS } from "../device/spike.mjs";

const HERE = path.dirname(fileURLToPath(import.meta.url));
const REPO = path.resolve(HERE, "../../..");
const TOOLS = path.join(REPO, "tools");
const WS = path.dirname(REPO);
const PY = fs.existsSync(path.join(WS, ".venv/bin/python")) ? path.join(WS, ".venv/bin/python") : "python3";
const PAL = path.join(TOOLS, "web/assets/palette");
const read = (p) => JSON.parse(fs.readFileSync(p, "utf8"));
const DOC = read(path.join(TOOLS, "web/assets/commands.json"));
const def = (id) => DOC.commands.find((c) => c.id === id);

const tests = [];
const test = (name, fn) => tests.push([name, fn]);

/** A registry on the given page with a fake confirm and storage; records calls and events. */
async function make({ page = "device", handlers = {}, answer = true, ctx = {} } = {}) {
  const log = { confirms: [], events: [], nav: [] };
  const store = new Map();
  const storage = { getItem: (k) => store.get(k) ?? null, setItem: (k, v) => store.set(k, v) };
  const reg = R.createRegistry({
    confirm: async (d, value, text) => (log.confirms.push({ id: d.id, text }), answer),
    storage, platform: "linux", navigate: (url) => log.nav.push(url),
  });
  for (const t of ["register", "unregister", "context", "execute", "result", "error", "cancel"])
    reg.addEventListener(t, (e) => log.events.push([t, e.detail.id]));
  await reg.load(structuredClone(DOC), { page, handlers });
  reg.setContext(ctx);
  log.events.length = 0;
  return { reg, log, store };
}

test("1: commands.json loads; ids, effects, confirm, contexts", async () => {
  const { reg } = await make();
  assert.equal(reg.list().length, DOC.commands.length);
  for (const c of DOC.commands) assert.deepEqual(R.defProblems(c, DOC.contexts), [], c.id);
  assert.deepEqual(DOC.agent_defaults, { read: "allow", local: "allow", device: "approve", destructive: "typed-approval" });
});

test("2: fuzzy ranking + highlight indices", async () => {
  const { reg } = await make();
  assert.equal(reg.list("inst")[0].def.id, "sprl.install");
  assert.equal(reg.list("flash")[0].def.id, "sprl.device.flash");
  assert.deepEqual(R.fuzzy("dl", "Debug: Device log").hits, [0, 14]);
  assert.equal(R.fuzzy("zz", "Debug: Device log"), null);
  assert.ok(R.fuzzy("dev", "Device").score > R.fuzzy("dev", "xdxexv").score);
});

test("3: when: AND, !, unknown = false, reason", () => {
  const d = { when: ["spikeConnected", "!busy"] };
  assert.deepEqual(R.whenOk(d, { spikeConnected: true }), { enabled: true, reason: "" });
  assert.deepEqual(R.whenOk(d, { spikeConnected: true, busy: true }), { enabled: false, reason: "not while busy" });
  assert.deepEqual(R.whenOk(d, {}), { enabled: false, reason: "needs spikeConnected" });
  assert.deepEqual(R.whenOk({ when: ["nope"] }, { other: 1 }), { enabled: false, reason: "needs nope" });
});

test("4: arg vectors (shared with test_commands_registry.py)", () => {
  for (const v of read(path.join(PAL, "arg-vectors.json"))) {
    const r = R.validate(v.schema, v.input);
    assert.deepEqual(r, v.ok ? { ok: true, value: v.value } : { ok: false, error: v.error }, JSON.stringify(v));
  }
});

test("4b: toArgv == sprl_commands.to_argv for every example", () => {
  const cases = DOC.commands.filter((c) => c.effect !== "destructive" && c.run.cli)
    .flatMap((c) => c.examples.flatMap((e) => [false, true].map((yes) => [c.id, e.args, yes])));
  const js = cases.map(([id, args, yes]) => R.toArgv(def(id), args, { yes }));
  const py = JSON.parse(execFileSync(PY, ["-c", `import sys, json; sys.path.insert(0, ${JSON.stringify(TOOLS)})
import sprl_commands as sc
d = sc.load()
print(json.dumps([sc.to_argv(d, i, a, yes=y) for i, a, y in json.loads(sys.argv[1])]))`, JSON.stringify(cases)], { encoding: "utf8" }));
  assert.deepEqual(js, py);
});

test("5: execute: read never confirms; device confirms with text; cancel; validation first; recents", async () => {
  const ran = [];
  const { reg, log, store } = await make({ handlers: {
    spikeStep: (v) => (ran.push(["step", v.step]), { ok: true, text: "done" }),
    spikeSelfwrite: () => (ran.push(["selfwrite"]), { ok: true }),
  }, ctx: { spikeConnected: true } });
  // read on another page = go there, no confirm, no write
  await reg.execute("sprl.editors.export", { kind: "led" });
  assert.deepEqual(log.nav, ["../editors/#palette=sprl.editors.export"]);
  assert.equal(log.confirms.length, 0);
  // spike steps are read (they reset the spike, never write flash): no confirm
  await reg.execute("sprl.spike.step", { step: "2.1" });
  assert.equal(log.confirms.length, 0);
  assert.deepEqual(ran, [["step", "2.1"]]);
  // validation fails before any confirm
  const n = log.confirms.length;
  await assert.rejects(reg.execute("sprl.spike.step", { step: "7.1" }), /not an allowed value/);
  assert.equal(log.confirms.length, n);
  // when blocks
  reg.setContext({ busy: true });
  await assert.rejects(reg.execute("sprl.spike.step", { step: "2.1" }), /not while busy/);
  reg.setContext({ busy: false });
  // a commands.json entry with no CLI route (connection is implicit there) is studio-only
  assert.throws(() => R.toArgv(def("sprl.spike.connect"), {}), /no CLI route/);
  // host-only = copy the CLI command (no --yes), after the confirm for device commands
  const r = await reg.execute("sprl.install", { target: "apps/blink", slot: 3 });
  assert.equal(r.copy, "sprl install apps/blink --slot=3");
  assert.deepEqual(log.confirms.at(-1).text, "Write apps/blink into library slot 3? This replaces what the slot holds.");
  assert.deepEqual(JSON.parse(store.get("sprl.palette.recent")), ["sprl.install", "sprl.spike.step", "sprl.editors.export"]);
  assert.deepEqual(log.events.filter(([t]) => t === "result").map(([, id]) => id),
    ["sprl.editors.export", "sprl.spike.step", "sprl.install"]);

  const c = await make({ handlers: { spikeSelfwrite: () => ran.push(["selfwrite"]) }, answer: false, ctx: { spikeConnected: true } });
  assert.deepEqual(await c.reg.execute("sprl.spike.selfwrite"), { ok: false, canceled: true });
  assert.ok(!ran.some(([k]) => k === "selfwrite"));
  assert.deepEqual(c.log.events, [["execute", "sprl.spike.selfwrite"], ["cancel", "sprl.spike.selfwrite"]]);
  assert.equal(c.store.get("sprl.palette.recent"), undefined);
  assert.equal(c.log.confirms[0].text, STEPS.flatMap((s) => s.actions).find((a) => a.confirm).confirm);
});

test("5b: recents: ids only, newest first, at most 8", async () => {
  const { reg, store } = await make({ page: "preview", handlers: { pressKey: () => ({ ok: true }) }, ctx: { simLive: true } });
  const ids = DOC.commands.filter((c) => c.run.host && c.effect === "read").map((c) => c.id);
  for (const id of ids) await reg.execute(id, def(id).examples[0].args);
  await reg.execute("sprl.preview.press", { key: "play" });
  const rec = JSON.parse(store.get("sprl.palette.recent"));
  assert.equal(rec.length, Math.min(8, ids.length + 1));
  assert.equal(rec[0], "sprl.preview.press");
  assert.ok(rec.every((x) => typeof x === "string" && def(x)));
  assert.equal(reg.list()[0].def.id, "sprl.preview.press");
});

test("6: seal: ext gets read/local + mod. ids; never sprl., device or destructive", async () => {
  const { reg } = await make();
  const ext = (id, effect = "read", more = {}) =>
    ({ id, title: id, effect, args: { type: "object", properties: {}, additionalProperties: false }, ...more });
  reg.register(ext("page.local.thing"), () => {});               // before seal: allowed
  reg.seal();
  await assert.rejects(reg.load(DOC), /sealed/);
  reg.register(ext("mod.drums.flash-leds", "read"), () => {});
  reg.register(ext("mod.drums.save-pattern", "local"), () => {});
  assert.equal(reg.list("save-pat")[0].source, "ext");
  assert.throws(() => reg.register(ext("mod.drums.wipe", "device", { confirm: { text: "x" } }), () => {}), /only read\/local/);
  assert.throws(() => reg.register(ext("mod.drums.nuke", "destructive", { confirm: { text: "x", typed: "X", warning: "w" } }), () => {}), /only read\/local/);
  assert.throws(() => reg.register(ext("other.tool.wipe", "device", { confirm: { text: "x" } }), () => {}), /only read\/local/);
  assert.throws(() => reg.register(ext("sprl.fake"), () => {}), /reserved/);
  assert.throws(() => reg.register(ext("mod.drums"), () => {}), /mod\.<name>\.<command>/);
  assert.throws(() => reg.register(ext("sprl.install"), () => {}), /reserved|already/);
  // ext keybinding cannot take a built-in one
  const warn = console.warn;
  console.warn = () => {};
  try {
    reg.register(ext("mod.drums.a", "read", { keybinding: "mod+k" }), () => {});
    reg.register(ext("mod.drums.b", "read", { keybinding: "mod+k" }), () => {});
  } finally { console.warn = warn; }
  assert.deepEqual(reg.keybindings().filter((b) => b.key === "mod+k").map((b) => b.id), ["mod.drums.a"]);
});

test("7: no bypass: no imports, flash only hands off, destructive denied to CLI, typed approval for agents", async () => {
  const src = fs.readFileSync(path.join(PAL, "registry.mjs"), "utf8");
  assert.ok(!/^\s*import\b|\bimport\(/m.test(src), "registry.mjs imports nothing");
  for (const c of DOC.commands.filter((x) => x.effect === "destructive")) {
    assert.match(c.run.browser.handler, /^handoff:/, c.id);
    assert.throws(() => R.toArgv(c, c.examples[0].args, { yes: true }), /destructive/);
    assert.equal(R.agentPolicy(c, DOC.agent_defaults), "typed-approval");
    assert.ok(c.confirm.typed && c.confirm.warning, c.id);
  }
  // a destructive command whose browser route is not a hand-off never runs
  const bad = structuredClone(DOC);
  bad.commands.find((c) => c.id === "sprl.device.flash").run.browser.handler = "flashNow";
  let flashed = false;
  const reg = R.createRegistry({ confirm: async () => true, storage: null, navigate: () => {} });
  await reg.load(bad, { page: "device", handlers: { flashNow: () => { flashed = true; } } });
  await assert.rejects(reg.execute("sprl.device.flash", {}), /only hand off/);
  assert.equal(flashed, false);
  // the hand-off itself: no confirm needed, handler only navigates/focuses
  const { reg: r2, log } = await make({ handlers: { "handoff:flash": () => ({ ok: true, text: "Flash tab" }) } });
  assert.equal((await r2.execute("sprl.device.flash", {})).text, "Flash tab");
  assert.equal(log.confirms.length, 0);
  assert.throws(() => R.createRegistry({}), /confirm/);
});

test("7b: host route: run.host commands run on the agent server, else copy the CLI command", async () => {
  const { hostRun } = await import("../assets/commands.mjs");
  const calls = [];
  const fake = (status, body, err) => async (url, init) => {
    calls.push({ url, ...init, body: JSON.parse(init.body) });
    if (err) throw err;
    return { ok: status === 200, status, json: async () => body };
  };
  // no server (main's 503), a plain browser (404), no studio at all (fetch throws): null = copy
  for (const f of [fake(503, {}), fake(404, {}), fake(0, null, new TypeError("Failed to fetch"))])
    assert.equal(await hostRun(def("sprl.mod.check"), { mod: "m" }, { fetch: f }), null);
  assert.match(calls[0].url, /\/agent-api\/run$/);
  assert.deepEqual(calls[0].body, { id: "sprl.mod.check", args: { mod: "m" } });
  assert.equal(calls[0].method, "POST");
  assert.equal(calls[0].headers["Content-Type"], "application/json");
  assert.ok(!JSON.stringify(calls[0]).includes("Bearer"), "the page never holds the token");
  // ran: the result's last text line; device commands carry confirm: true (the palette confirmed)
  const ok = fake(200, { structuredContent: { ok: true, decision: "approved", text: "a\nwritten slot 3\n" } });
  assert.deepEqual(await hostRun(def("sprl.install"), { target: "apps/blink", slot: 3 }, { fetch: ok }),
    { ok: true, text: "Install app into library slot: ran on the agent server (approved). written slot 3" });
  assert.deepEqual(calls.at(-1).body, { id: "sprl.install", args: { target: "apps/blink", slot: 3, confirm: true } });
  const bad = fake(200, { isError: true, structuredContent: { ok: false, decision: "denied", error: "busy: try again" } });
  assert.deepEqual(await hostRun(def("sprl.mod.check"), { mod: "m" }, { fetch: bad }),
    { ok: false, text: `${def("sprl.mod.check").title}: busy: try again (agent server)` });
  // destructive: confirm plus the typed word, passed through as typed
  await hostRun(def("sprl.device.flash"), { bin: "b" }, { fetch: ok, typed: "ERASE" });
  assert.deepEqual(calls.at(-1).body, { id: "sprl.device.flash", args: { bin: "b", confirm: true }, typed: "ERASE" });

  // the registry: host() first, the copy when it returns null; after the device confirm only
  const seen = [];
  const reg = R.createRegistry({ confirm: async () => false, storage: null, navigate: () => {} });
  let answer = null;
  await reg.load(structuredClone(DOC), { page: "device", host: async (d, args) => (seen.push([d.id, args]), answer) });
  assert.deepEqual(await reg.execute("sprl.install", { target: "a" }), { ok: false, canceled: true });
  assert.deepEqual(seen, []); // canceled: never sent
  assert.equal((await reg.execute("sprl.mod.check", { mod: "m" })).copy, "sprl mod check m");
  answer = { ok: true, text: "ran" };
  assert.deepEqual(await reg.execute("sprl.mod.check", { mod: "m" }), { ok: true, text: "ran" });
  assert.deepEqual(seen, [["sprl.mod.check", { mod: "m" }], ["sprl.mod.check", { mod: "m" }]]);
  // no run.host (no studio route of its own): never sent to the server
  assert.equal((await reg.execute("sprl.studio", {})).copy, "sprl studio");
  assert.equal(seen.length, 2);
  // destructive stays hand-off only, host or not
  const r2 = R.createRegistry({ confirm: async () => true, storage: null, navigate: () => {} });
  await r2.load(structuredClone(DOC), { page: "editors", host: async () => { throw new Error("must not run"); } });
  await r2.execute("sprl.device.flash", {}); // navigates to the Flash tab, nothing else
});

// The studio pages, per run.browser.page, and the handler map each passes to studioPalette().
const WEB = path.join(TOOLS, "web");
const PAGES = {
  device: ["device/page.mjs"],
  editors: ["editors/index.html", "editors/led.html", "editors/input.html", "editors/manifest.html"],
  catalog: ["catalog/index.html"],
  preview: ["preview/index.html"],
};
const src = (f) => fs.readFileSync(path.join(WEB, f), "utf8");
/** The keys of the flat object literal passed as studioPalette("<page>", { ... }). */
function handlerKeys(f, page) {
  const m = new RegExp(`studioPalette\\("${page}", \\{([^}]*)\\}`).exec(src(f));
  assert.ok(m, `${f}: no studioPalette("${page}", {...})`);
  return m[1].split(",").map((s) => /^\s*(?:"([^"]+)"|(\w+))\s*(?::|$)/.exec(s)).filter(Boolean).map((x) => x[1] || x[2]);
}
/** The body of `function name` / `async function name` in a source file. */
const fnBody = (text, name) => {
  const i = text.search(new RegExp(`(async )?function ${name}\\(`));
  assert.ok(i >= 0, `no function ${name}`);
  const eol = text.indexOf("\n", i);
  return text.slice(i, text.slice(i, eol).endsWith("}") ? eol : text.indexOf("\n}\n", i) + 2); // one-liner or block
};

test("8: every run.browser.handler exists in its page's handler map", () => {
  for (const [page, files] of Object.entries(PAGES)) {
    const want = DOC.commands.filter((c) => c.run.browser?.page === page).map((c) => c.run.browser.handler);
    for (const f of files) {
      const have = handlerKeys(f, page);
      for (const h of want) assert.ok(have.includes(h), `${f}: handler ${h} missing`);
    }
  }
  for (const c of DOC.commands) if (c.run.browser) assert.ok(c.run.browser.page in PAGES || c.run.browser.page === "*", c.id);
});

test("8a: every-page commands: navigation + shared handlers from commands.mjs, the same on each page", async () => {
  const { NAV, SHARED } = await import("../assets/commands.mjs");
  const every = DOC.commands.filter((c) => c.run.browser?.page === "*");
  assert.deepEqual(every.map((c) => c.run.browser.handler).sort(), [...Object.keys(NAV), ...Object.keys(SHARED)].sort());
  for (const c of every) assert.equal(c.effect, c.run.browser.handler in NAV ? "read" : "local", c.id);
  for (const page of Object.keys(PAGES)) {
    const { reg, log } = await make({ page, handlers: { "go.flash": () => log.nav.push("flash") } });
    await reg.execute("sprl.go.flash");
    assert.deepEqual(log.nav, ["flash"]);
    assert.equal(log.confirms.length, 0);
  }
});

test("8b: the device page's flash handler is the hand-off; selfwrite button == palette dialog", () => {
  const page = src("device/page.mjs");
  assert.match(page, /"handoff:flash": flashHandoff/);
  const body = fnBody(page, "flashHandoff");
  assert.match(body, /showTab\("tab-flash"\)/);
  assert.match(body, /focusAfterPalette\(\$\("f-bin"\)\)/);
  assert.ok(!/F\.|flash\(|confirm|f-go|serial|write/i.test(body.replace(/flashHandoff|tab-flash/g, "")), body);
  // the flash flow still starts from #f-go and asks the erase dialog before it opens any port
  const go = page.indexOf('$("f-go").addEventListener("click", async () => {');
  const flow = page.slice(go, page.indexOf("\n});", go));
  assert.ok(go > 0 && flow.indexOf("confirmDialog(") > 0 && flow.indexOf("confirmDialog(") < flow.indexOf("openPort("), flow);
  // selfwrite: the button runs the palette command, so both show commands.json's confirm text,
  // which is spike.mjs's own text for the action
  const sw = STEPS.flatMap((s) => s.actions).find((a) => a.confirm);
  assert.equal(def("sprl.spike.selfwrite").confirm.text, sw.confirm);
  assert.match(page, /reg\.execute\("sprl\.spike\.selfwrite"\)/);
  assert.equal(fnBody(page, "spikeSelfwrite").includes("confirm"), false); // the registry confirms, once
});

test("8c: palette selfwrite and the button's route show the same dialog text", async () => {
  const ran = [];
  const { reg, log } = await make({ handlers: { spikeSelfwrite: () => { ran.push(1); } }, ctx: { spikeConnected: true } });
  await reg.execute("sprl.spike.selfwrite", {});
  const sw = STEPS.flatMap((s) => s.actions).find((a) => a.confirm);
  assert.deepEqual(log.confirms.map((c) => c.text), [sw.confirm]);
  assert.deepEqual(ran, [1]);
});

test("9: keybindings: mod = ctrl / meta on mac, shift, F1", () => {
  const ev = (key, m = {}) => ({ key, ctrlKey: false, metaKey: false, altKey: false, shiftKey: false, ...m });
  assert.ok(R.keyMatches("mod+shift+p", ev("P", { ctrlKey: true, shiftKey: true }), "linux"));
  assert.ok(!R.keyMatches("mod+shift+p", ev("P", { ctrlKey: true, shiftKey: true }), "mac"));
  assert.ok(R.keyMatches("mod+shift+p", ev("p", { metaKey: true, shiftKey: true }), "mac"));
  assert.ok(!R.keyMatches("mod+shift+p", ev("p", { ctrlKey: true }), "linux"));
  assert.ok(R.keyMatches("f1", ev("F1")));
  assert.ok(!R.keyMatches("f1", ev("F1", { altKey: true })));
  assert.throws(() => R.parseKey("hyper+x"), /bad key/);
});

test("10: spike step enum == spike.mjs STEPS minus confirm and note actions", () => {
  const want = STEPS.flatMap((s) => s.actions.map((a, i) => (a.cmds && !a.confirm ? `${s.n}.${i + 1}` : null))).filter(Boolean);
  assert.deepEqual(def("sprl.spike.step").args.properties.step.enum, want);
});

test("11: rows(): labels, highlights, hints, disabled reasons, status", async () => {
  const { reg } = await make({ page: "device", handlers: { spikeStep: () => {}, spikeSelfwrite: () => {} } });
  const v = P.rows(P.initial(reg.list("inst"), { page: "device" }));
  const o = v.options[0];
  assert.equal(o.key, "sprl.install");
  assert.equal(o.label, "Device: Install app into library slot");
  assert.equal(o.segments.map((s) => s.text).join(""), o.label);
  assert.equal(o.segments.filter((s) => s.mark).map((s) => s.text).join("").toLowerCase(), "inst");
  assert.equal(o.hint, "Copy CLI command");
  // an agent server answers: host commands run there, so the hint says Run (browser routes unchanged)
  const hv = P.rows(P.initial(reg.list(""), { page: "device", host: true })).options;
  assert.equal(hv.find((x) => x.key === "sprl.install").hint, "Run");
  assert.equal(hv.find((x) => x.key === "sprl.editors.export").hint, "Opens editors");
  const { hostReady } = await import("../assets/commands.mjs");
  const urls = [];
  const probe = (r) => async (url) => (urls.push(url), r instanceof Error ? Promise.reject(r) : r);
  assert.equal(await hostReady({ fetch: probe({ ok: true }) }), true);
  assert.match(urls[0], /\/agent-api\/state$/);
  for (const r of [{ ok: false, status: 503 }, { ok: false, status: 404 }, new TypeError("Failed to fetch")])
    assert.equal(await hostReady({ fetch: probe(r) }), false);
  assert.equal(v.active, 0);
  assert.equal(v.status, `${v.options.length} commands`);
  const all = P.rows(P.initial(reg.list(""), { page: "device" })).options;
  const step = all.find((x) => x.key === "sprl.spike.step");
  assert.deepEqual([step.disabled, step.reason, step.effect], [true, "needs spikeConnected", "read"]);
  assert.equal(all.find((x) => x.key === "sprl.spike.selfwrite").effect, "device");
  assert.equal(all.find((x) => x.key === "sprl.editors.export").hint, "Opens editors");
  assert.equal(all.find((x) => x.key === "sprl.device.flash").effect, "destructive");
  assert.equal(P.rows(P.initial([])).status, "No matching commands");
  assert.equal(P.rows(P.initial(reg.list(""), { active: 999 })).active, all.length - 1);
  assert.equal(P.keyLabel("mod+shift+p", "mac"), "Cmd+Shift+P");
  assert.equal(P.keyLabel("mod+shift+p"), "Ctrl+Shift+P");
  assert.equal(P.keyLabel("f1"), "F1");
  // no category: the label drops ": " and the hits shift with it
  const bare = { def: { id: "x.y", title: "Hello", effect: "read" }, enabled: true, reason: "", hits: [2, 3] };
  assert.deepEqual(P.rows(P.initial([bare])).options[0].segments, [{ text: "He", mark: true }, { text: "llo", mark: false }]);
});

test("11b: press(): moves, wraps, pages, Tab, Escape, disabled Enter", async () => {
  const { reg } = await make();
  const st = P.initial(reg.list(""));
  const n = st.list.length;
  const go = (s, ...keys) => keys.reduce((a, k) => P.press(a, k).st, s);
  assert.equal(go(st, "ArrowDown").active, 1);
  assert.equal(go(st, "ArrowUp").active, n - 1);              // wraps
  assert.equal(go(st, "ArrowUp", "ArrowDown").active, 0);
  assert.equal(go(st, "PageDown").active, Math.min(8, n - 1));
  assert.equal(go(st, ...Array(Math.ceil(n / 8) + 1).fill("PageDown")).active, n - 1); // clamps
  assert.equal(go(st, "PageDown", "PageUp").active, 0);
  assert.deepEqual(P.press(st, "Tab"), { st, act: null });
  assert.equal(P.press(st, "Escape").act, "close");
  assert.equal(P.press(st, "a"), null);                     // typing belongs to the input
  assert.equal(P.press(st, "Backspace"), null);
  // Enter on a disabled command: its reason, no run
  const i = st.list.findIndex((x) => x.def.id === "sprl.spike.selfwrite");
  const r = P.press({ ...st, active: i }, "Enter");
  assert.equal(r.act, null);
  assert.equal(r.st.msg, "Spike: Spike selfwrite: not available on this page"); // no handler wired in make()
  assert.equal(P.rows(r.st).status, r.st.msg);
  // Enter on a command with no required args runs it
  const j = st.list.findIndex((x) => x.def.id === "sprl.doctor");
  assert.deepEqual(P.press({ ...st, active: j }, "Enter").act, { run: "sprl.doctor", args: {} });
});

test("11c: argument steps: text, enum, integer as you type, boolean, back, multi-step", async () => {
  const { reg } = await make({ page: "preview", handlers: { pressKey: () => {} }, ctx: { simLive: true } });
  const pick = (id) => P.start(P.initial(reg.list("")), reg.get(id));
  // text: empty Enter = required, then runs with the typed value
  let { st, act } = pick("sprl.install");
  assert.equal(act, null);
  let v = P.rows(st);
  assert.equal(v.placeholder, "app dir or .sprl file");
  assert.equal(v.step, "Install app into library slot: target (1 of 1)");
  assert.equal(v.status, "Install app into library slot: target (1 of 1): app dir or .sprl file");
  assert.equal(v.options.length, 0);
  assert.equal(P.press(st, "Enter").st.msg, "target: required");
  assert.deepEqual(P.press({ ...st, query: "apps/blink" }, "Enter").act, { run: "sprl.install", args: { target: "apps/blink" } });
  // enum: filtered rows, arrows, Enter
  ({ st } = pick("sprl.preview.press"));
  assert.deepEqual(P.rows(st).options.map((o) => o.value), def("sprl.preview.press").args.properties.key.enum);
  st = { ...st, query: "vol" };
  assert.deepEqual(P.rows(st).options.map((o) => o.value), ["vol_down", "vol_up"]);
  st = P.press(st, "ArrowDown").st;
  assert.deepEqual(P.press(st, "Enter").act, { run: "sprl.preview.press", args: { key: "vol_up" } });
  assert.equal(P.rows({ ...st, query: "zzz" }).error, "key: not an allowed value");
  // integer: min/max while typing; boolean: Yes/No
  const cmd = { id: "x.n", title: "N", effect: "read", run: {}, args: { type: "object", required: ["n", "b"],
    properties: { n: { type: "integer", minimum: 0, maximum: 31 }, b: { type: "boolean" } } } };
  ({ st } = P.start(P.initial([]), cmd));
  assert.equal(P.rows({ ...st, query: "40" }).error, "n: above 31");
  assert.equal(P.rows({ ...st, query: "x" }).error, "n: want integer");
  assert.equal(P.rows({ ...st, query: "1.5" }).error, "n: want integer");
  assert.equal(P.rows({ ...st, query: "3" }).error, "");
  assert.equal(P.press({ ...st, query: "40" }, "Enter").st.msg, "n: above 31");
  st = P.press({ ...st, query: "3" }, "Enter").st;
  assert.deepEqual([st.idx, st.args, st.query], [1, { n: 3 }, ""]);
  assert.deepEqual(P.rows(st).options.map((o) => [o.label, o.value]), [["Yes", true], ["No", false]]);
  assert.deepEqual(P.press(P.press(st, "ArrowDown").st, "Enter").act, { run: "x.n", args: { n: 3, b: false } });
  // Backspace with text = the input's; on empty = back a step; Escape = back a step
  assert.equal(P.press({ ...st, query: "y" }, "Backspace"), null);
  const b1 = P.press(st, "Backspace").st;
  assert.deepEqual([b1.idx, b1.args, b1.cmd.id], [0, {}, "x.n"]);
  const b0 = P.press(b1, "Escape");
  assert.deepEqual([b0.st.cmd, b0.act], [null, null]);       // back to the command list, not closed
  // multi-step with a real command
  ({ st } = pick("sprl.mod.pack"));
  st = P.press({ ...st, query: "mymod" }, "Enter").st;
  assert.equal(P.rows(st).step, "Pack a mod: output (2 of 2)");
  assert.deepEqual(P.press({ ...st, query: "m.sprlmod" }, "Enter").act, { run: "sprl.mod.pack", args: { dir: "mymod", output: "m.sprlmod" } });
  // arrays split on spaces/commas
  assert.deepEqual(P.parseArg({ type: "array" }, "a.t, b.t c.t"), ["a.t", "b.t", "c.t"]);
});

test("11d: typed-word gate: exact match only; palette.mjs imports only the registry", () => {
  assert.ok(P.typedOk("ERASE", "ERASE"));
  for (const x of ["erase", " ERASE", "ERASE ", "ERAS", ""]) assert.ok(!P.typedOk("ERASE", x), x);
  assert.ok(!P.typedOk("", ""));
  assert.ok(!P.typedOk(undefined, "undefined"));
  const src = fs.readFileSync(path.join(PAL, "palette.mjs"), "utf8");
  assert.deepEqual([...src.matchAll(/^\s*import\b.*?from\s+"([^"]+)"/gm)].map((m) => m[1]), ["./registry.mjs"]);
  assert.ok(!/\bimport\(/.test(src));
});

test("12: agent banner: none / sim / usb / stopped / server gone; agentState reads the proxy", async () => {
  const { agentBanner, agentState } = await import("../assets/commands.mjs");
  assert.equal(agentBanner(null), null); // none, and server gone (agentState -> null)
  assert.deepEqual(agentBanner({ target: "sim", stopped: false }), { title: "Agent server running (target: sim).",
    note: "", button: "Stop", action: "stop", held: false });
  const usb = agentBanner({ target: "usb", stopped: false });
  assert.deepEqual([usb.title, usb.held, usb.action], ["Agent server running (target: usb).", true, "stop"]);
  assert.match(usb.note, /serial port/);
  for (const target of ["sim", "usb"]) {
    const s = agentBanner({ target, stopped: true });
    assert.deepEqual([s.title, s.button, s.action, s.held], ["Agent stopped.", "Resume", "resume", false]);
  }
  const urls = [];
  const probe = (r) => async (url) => (urls.push(url), r instanceof Error ? Promise.reject(r) : r);
  assert.deepEqual(await agentState({ fetch: probe({ ok: true, json: async () => ({ target: "sim" }) }) }), { target: "sim" });
  assert.match(urls[0], /\/agent-api\/state$/);
  for (const r of [{ ok: false, status: 503 }, new TypeError("Failed to fetch"), { ok: true, json: async () => { throw new SyntaxError("x"); } }])
    assert.equal(await agentState({ fetch: probe(r) }), null);
  const src = fs.readFileSync(path.join(TOOLS, "web/assets/commands.mjs"), "utf8");
  assert.match(src, /if \(page !== "agent"\) agentBannerMount/);
});

test("13: file inputs: our lowercase button + file name; the input stays, hidden, and is still what the page reads", async () => {
  const { fileButtons } = await import("../assets/commands.mjs");
  const node = (props = {}) => {
    const on = {};
    return { ...props, dataset: {}, attrs: {}, classList: { set: new Set(), add(c) { this.set.add(c); } },
      setAttribute(k, v) { this.attrs[k] = v; }, addEventListener(t, f) { on[t] = f; }, fire: (t) => on[t](), after(...n) { this.next = n; } };
  };
  const prevDoc = globalThis.document;
  globalThis.document = { createElement: () => node() };
  try {
    let clicked = 0;
    const input = node({ files: [], labels: [{ textContent: " Firmware file (.bin) " }], click: () => clicked++ });
    const root = { querySelectorAll: (q) => (q.includes(":not([data-wrapped])") && "wrapped" in input.dataset ? [] : [input]) };
    fileButtons(root);
    const [btn, name] = input.next;
    assert.equal(btn.type, "button");
    assert.equal(btn.textContent, "choose file");
    assert.equal(btn.attrs["aria-label"], "Firmware file (.bin): choose file");
    assert.equal(name.textContent, "no file chosen");
    assert.ok(input.classList.set.has("sr") && input.tabIndex === -1);
    btn.fire("click");
    assert.equal(clicked, 1);
    input.files = [{ name: "zephyr.bin" }];
    input.fire("change");
    assert.equal(name.textContent, "zephyr.bin");
    input.files = [];
    input.fire("change");
    assert.equal(name.textContent, "no file chosen");
    input.next = null;
    fileButtons(root); // wrapped once only
    assert.equal(input.next, null);
  } finally {
    globalThis.document = prevDoc;
  }
});

let fail = 0;
for (const [name, fn] of tests) {
  try {
    await fn();
    console.log(`ok   ${name}`);
  } catch (e) {
    fail++;
    console.log(`FAIL ${name}\n${e.stack}`);
  }
}
console.log(`${tests.length - fail}/${tests.length} passed`);
process.exit(fail ? 1 : 0);
