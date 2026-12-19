// SPDX-License-Identifier: Apache-2.0
// The rendered SP-1 picture, from assets/render/manifest.json:
//   {version, size: [w, h], fps, home, home_boxes: {<id>: [x, y, w, h]},
//    controls: {<id>: {label, clip, fallback, poster, box: [x, y, w, h], frames}}}
// Control ids are the sim's names: keys track_1..4, play, fn, rwd, fwd, vol_down, vol_up; faders
// fader_1..4; LEDs led_track_1..4 (left to right), led_play_1..4 (top to bottom: led_play_1 =
// P1.13, the top one, as on the board and in the Adafruit guide; the render places them so). box is in `size` pixels of that control's poster,
// home_boxes in pixels of home. Fader boxes are the knob center's travel (v = 1 at the top).
// select(id) plays the control's clip, then holds its poster with live overlays (LED glow, fader
// readout, press state) placed by box; back() plays the reverse clip (`back`) to home, cutting if
// there is none. Either can interrupt a flight (fly() below). Potato mode (potato() below: reduced
// motion, save-data, a weak machine, the sprl.potato override, or a clip that failed this session):
// straight to the poster or home, no <video> is created and no clip is fetched.
// surface(h) makes home a control surface: hit areas over home_boxes call h.press(key, down) and
// h.fader(n, v); Shift+click (or Shift+Enter) on one flies to its close-up instead.
// No manifest or no home picture (file://, not rendered yet): mount() resolves to null and the
// page keeps its own drawing.
const BASE = new URL("render/", import.meta.url);

// ---- potato mode --------------------------------------------------------------------------------
export const POTATO_KEY = "sprl.potato"; // localStorage: "on" | "off" | "auto" (default)
export const POTATO_MODES = ["auto", "on", "off"];
const FAILED_KEY = "sprl.potato.failed"; // sessionStorage: a clip failed or stalled this session
const STALL_MS = 800; // a clip's first frame must be ready within this, or posters from then on

/**
 * Posters instead of clips? DOM-free. prefs: {reducedMotion, saveData}; hw: {cores, memory}
 * (navigator.hardwareConcurrency / deviceMemory, undefined where the browser hides them);
 * override: "on" | "off" | "auto" (anything else = auto); failed: a clip failed to decode or
 * stalled this session, which wins even over "off" (that clip cannot be shown anyway).
 */
export function potato({ prefs = {}, hw = {}, override = "auto", failed = false } = {}) {
  if (failed || override === "on") return true;
  if (override === "off") return false;
  const weak = (n) => typeof n === "number" && n <= 4;
  return !!(prefs.reducedMotion || prefs.saveData || weak(hw.cores) || weak(hw.memory));
}

const tryStore = (f) => { try { return f(); } catch { return null; } }; // storage can be blocked
/** `?potato=on|off|auto` on the page URL (`sprl studio --potato`) -> remembered in localStorage. */
export function rememberPotato(search = globalThis.location?.search || "") {
  const m = new URLSearchParams(search).get("potato");
  if (POTATO_MODES.includes(m)) tryStore(() => localStorage.setItem(POTATO_KEY, m));
}
/** potato() for this browser, now. */
export function potatoNow() {
  rememberPotato();
  const nav = globalThis.navigator || {};
  return potato({
    prefs: { reducedMotion: matchMedia("(prefers-reduced-motion: reduce)").matches, saveData: !!nav.connection?.saveData },
    hw: { cores: nav.hardwareConcurrency, memory: nav.deviceMemory },
    override: tryStore(() => localStorage.getItem(POTATO_KEY)) || "auto",
    failed: tryStore(() => sessionStorage.getItem(FAILED_KEY)) === "1",
  });
}
const clipFailed = () => tryStore(() => sessionStorage.setItem(FAILED_KEY, "1"));

// ---- flight: home <-> close-up ------------------------------------------------------------------
// States: home | flyIn(id) | close(id) | flyOut(id, next). Forward clips fly in; reverse clips
// (manifest .back, frame k == forward frame N-1-k) fly out, since a browser can't play backwards.
// gen counts clip starts and rests: an `ended`/`fail` from an older clip is ignored.
export const HOME = Object.freeze({ s: "home", id: null, next: null, gen: 0 });

/**
 * One transition, DOM-free. ev: {type: "select", id} | {type: "back"} | {type: "ended" | "fail", gen}.
 * env: can(id, "in" | "out") = that clip can play now (exists, not potato); frames(id) = N;
 * frame = the frame on screen of the clip in flight. Returns {st, act}; act is null (nothing to do),
 * {play: id, dir, from} (start that clip at frame `from`) or {rest: "close", id} | {rest: "home"} (cut).
 */
export function fly(st, ev, { can = () => false, frames = () => 60, frame = 0 } = {}) {
  const gen = st.gen + 1, same = { st, act: null };
  const n = frames(st.id), mirror = Math.min(n - 1, Math.max(0, n - 1 - Math.round(frame)));
  const close = (id) => ({ st: { s: "close", id, next: null, gen }, act: { rest: "close", id } });
  const home = () => ({ st: { s: "home", id: null, next: null, gen }, act: { rest: "home" } });
  const goIn = (id, from = 0) =>
    can(id, "in") ? { st: { s: "flyIn", id, next: null, gen }, act: { play: id, dir: "in", from } } : close(id);
  const goOut = (id, from, next) =>
    can(id, "out") ? { st: { s: "flyOut", id, next, gen }, act: { play: id, dir: "out", from } } : next ? goIn(next) : home();
  const { s, id } = st;
  switch (ev.type) {
    case "select":
      if (ev.id === id && s !== "flyOut") return same; // close A / flyIn A + select A
      if (s === "home") return goIn(ev.id);
      if (s === "close") return goOut(id, 0, ev.id);
      if (s === "flyIn") return goOut(id, mirror, ev.id); // reverse from here, then B
      return ev.id === id ? goIn(id, mirror) : { st: { ...st, next: ev.id }, act: null }; // flyOut: turn round, or queue B
    case "back":
      if (s === "close") return goOut(id, 0, null);
      if (s === "flyIn") return goOut(id, mirror, null);
      return s === "flyOut" && st.next ? { st: { ...st, next: null }, act: null } : same;
    case "ended":
    case "fail":
      if (ev.gen !== st.gen || (s !== "flyIn" && s !== "flyOut")) return same;
      if (s === "flyIn") return close(id);
      if (!st.next) return home();
      return ev.type === "fail" ? close(st.next) : goIn(st.next);
  }
  return same;
}

const opacity = (d) => (globalThis.PREVIEW ? globalThis.PREVIEW.ledOpacity(d) : d);
const div = (cls, parent) => parent.appendChild(Object.assign(document.createElement("div"), { className: cls }));

export async function loadManifest() {
  try {
    const r = await fetch(new URL("manifest.json", BASE));
    const m = r.ok ? await r.json() : null;
    const ok = m && Array.isArray(m.size) && m.size.length === 2 && m.size.every((n) => n > 0) &&
      typeof m.home === "string" && m.controls && typeof m.controls === "object";
    return ok ? m : null;
  } catch {
    return null;
  }
}

/** Load an image src; resolves true once decoded, false if it can't be shown. */
const show = (img, src) => { img.src = src; return img.decode().then(() => true, () => false); };

/** The picture as {el, select(id), back(), set(patch), surface(h), state()}, or null. Insert el where the drawing was. */
export async function mount(alt) {
  const m = await loadManifest();
  if (!m) return null;
  const [w, h] = m.size, url = (f) => new URL(f, BASE).href, home = url(m.home);
  const hb = m.home_boxes && typeof m.home_boxes === "object" ? m.home_boxes : {};
  const el = Object.assign(document.createElement("div"), { className: "devwrap render" });
  el.style.aspectRatio = `${w} / ${h}`;
  const img = el.appendChild(Object.assign(document.createElement("img"), { alt }));
  if (!(await show(img, home))) return null;
  const vids = []; // two <video>s, made on the first clip (never in potato mode): one on screen, the next clip loads in the other
  let vi = 0;
  const ov = div("ov", el);
  ov.setAttribute("aria-hidden", "true");
  const hits = div("hits", el);
  const backBtn = el.appendChild(Object.assign(document.createElement("button"), { type: "button", className: "back", textContent: "← whole device (esc)", hidden: true }));
  const live = { led: {}, fader: {}, down: {}, active: null }, clips = {};
  const fps = m.fps || 60;
  let st = HOME, shown = 0; // shown: frame on screen of the clip in flight (requestVideoFrameCallback)
  let pend = null; // the clip act loading, not yet on screen

  const pct = (v, of) => (100 * v) / of + "%";
  const at = (e, [x, y, bw, bh]) => Object.assign(e.style, { left: pct(x, w), top: pct(y, h), width: pct(bw, w), height: pct(bh, h) });
  function readout(id, [x, y, bw, bh], home) {
    // the render's knob is static; the live value is a readout. Close-up: beside the travel, at the
    // value's height (top = 100 %, bottom = 0 %, like the real fader). Home: the faders sit close
    // together, so above the travel, on the plain face.
    const r = div(home ? "readout above" : "readout", ov), v = live.fader[id] ?? 0;
    r.textContent = `${Math.round(v * 100)}%`;
    if (home) Object.assign(r.style, { left: pct(x + bw / 2, w), top: pct(y - bw / 2, h) });
    else Object.assign(r.style, { left: pct(x + bw, w), top: pct(y + (1 - v) * bh, h) });
  }
  function glow(id, box, duty) {
    const e = div("led", ov);
    at(e, box);
    e.appendChild(document.createElement("i")).style.opacity = opacity(duty);
  }

  function place() {
    ov.replaceChildren();
    hits.hidden = st.s !== "home";
    hits.inert = hits.hidden;
    backBtn.hidden = st.s === "home" || (st.s === "flyOut" && !st.next);
    for (const b of el.querySelectorAll("[data-key]")) b.classList.toggle("down", !!live.down[b.dataset.key]);
    for (const s of hits.querySelectorAll("[role=slider]")) s.setAttribute("aria-valuenow", Math.round((live.fader[s.dataset.id] ?? 0) * 100));
    if (st.s !== "home" && st.s !== "close") return; // overlays only at rest
    const cur = st.id;
    if (cur === null) {
      for (const [id, [x, y, bw, bh]] of Object.entries(hb)) {
        const d = live.led[id] ?? 0, s = bw / 4; // home LED boxes are padded hit boxes: a hole-sized dot at the center
        if (id.startsWith("led_") && d > 0) glow(id, [x + bw / 2 - s / 2, y + bh / 2 - s / 2, s, s], d);
      }
      if (live.active && hb[live.active]) readout(live.active, hb[live.active], true);
      return;
    }
    const box = m.controls[cur].box;
    if (!Array.isArray(box)) return;
    if (cur.startsWith("fader_")) return readout(cur, box);
    if (cur.startsWith("led_")) return glow(cur, box, live.led[cur] ?? 0);
    const e = div("press", ov);
    at(e, box);
    e.classList.toggle("down", !!live.down[cur]);
  }

  const frames = (id) => m.controls[id]?.frames || 60;
  const clipOf = (id, dir) => m.controls[id]?.[dir === "in" ? "clip" : "back"];
  // a blob URL: seekable and complete whatever the server does with Range requests
  const blob = (f) => (clips[f] ??= fetch(url(f)).then((r) => (r.ok ? r.blob() : Promise.reject(r.status)))
    .then(URL.createObjectURL, (e) => { delete clips[f]; throw e; }));

  function vid(k) {
    if (!vids[k]) {
      const v = Object.assign(document.createElement("video"), { muted: true, playsInline: true, preload: "auto" });
      v.setAttribute("aria-hidden", "true");
      v.style.opacity = "0"; // not `hidden`: a display:none video may not have its frame ready to paint
      (vids[k ^ 1] || img).after(v);
      // the exact frame on screen, for turning round mid-flight
      if ("requestVideoFrameCallback" in v) {
        const cb = (_, md) => { if (v === vids[vi]) shown = Math.round(md.mediaTime * fps); v.requestVideoFrameCallback(cb); };
        v.requestVideoFrameCallback(cb);
      }
      vids[k] = v;
    }
    return vids[k];
  }
  const frameNow = () => {
    const v = vids[vi];
    return !v ? 0 : "requestVideoFrameCallback" in v ? shown : Math.floor(v.currentTime * fps + 1e-3);
  };

  /** Load clip blob s into v at frame `from`; resolves once that frame is ready, rejects after STALL_MS. */
  function load(v, s, from) {
    return new Promise((res, rej) => {
      const timer = setTimeout(rej, STALL_MS);
      v.onerror = () => { clearTimeout(timer); rej(); };
      const seek = () => {
        v.addEventListener("seeked", () => { clearTimeout(timer); res(); }, { once: true });
        v.currentTime = (from + 0.5) / fps;
      };
      if (v.dataset.src === s && v.readyState >= 1) return seek();
      v.dataset.src = s;
      v.src = s;
      v.addEventListener("loadedmetadata", seek, { once: true });
    });
  }

  /** Play a clip from a frame. The clip on screen holds its frame until the new one is ready, then they swap. */
  async function run({ play: id, dir, from }, gen, held) {
    try {
      const s = await blob(clipOf(id, dir));
      if (gen !== st.gen) return;
      const k = vi ^ 1, v = vid(k);
      await Promise.all([load(v, s, from), held]);
      if (gen !== st.gen) return;
      const old = vids[vi];
      v.onended = () => go({ type: "ended", gen });
      shown = from;
      pend = null;
      vi = k;
      v.style.opacity = "1";
      img.style.opacity = "0"; // the clips have alpha: the still under them must not show through
      if (old) { old.onended = null; old.pause(); old.style.opacity = "0"; }
      await new Promise(requestAnimationFrame); // the start frame on screen for a frame before it moves on
      if (gen !== st.gen) return;
      await v.play();
    } catch {
      if (gen !== st.gen) return;
      pend = null;
      clipFailed(); // a clip failed or stalled: this machine gets posters from now on
      go({ type: "fail", gen });
    }
  }

  /** Cut to a still: home, or the close-up's poster (its fallback, else home). */
  async function rest({ rest: to, id }, gen) {
    const c = m.controls[id] || {};
    const still = async (f) => f && gen === st.gen && (await show(img, url(f)));
    const ok = to === "home" ? await still(m.home) : (await still(c.poster)) || (await still(c.fallback));
    if (gen !== st.gen) return;
    if (!ok) img.src = home;
    img.style.opacity = "";
    for (const v of vids) if (v) { v.onended = null; v.pause(); v.style.opacity = "0"; }
    place();
    // close-up reached: have the reverse clip loaded at its first frame, so back is instant
    const b = to === "close" && clipOf(id, "out");
    if (b && !potatoNow()) blob(b).then((s) => gen === st.gen && load(vid(vi ^ 1), s, 0)).catch(() => {});
  }

  function go(ev) {
    const p = potatoNow(), v = vids[vi];
    // the frame of the state's clip on screen; a clip still loading counts as its start frame
    const frame = pend ? pend.from : frameNow();
    const r = fly(st, ev, { can: (id, dir) => !p && !!clipOf(id, dir), frames, frame });
    st = r.st;
    place();
    if (!r.act) return;
    if (r.act.rest) { pend = null; return rest(r.act, st.gen); }
    // turning round mid-flight: freeze the clip on screen exactly at `frame`, the mirror of where the next one starts
    let held = null;
    if (v && !v.paused && !pend) {
      v.pause();
      held = new Promise((res) => { v.addEventListener("seeked", res, { once: true }); setTimeout(res, STALL_MS); v.currentTime = (frame + 0.5) / fps; });
    }
    if (r.act.dir === "in" && clipOf(r.act.play, "out")) blob(clipOf(r.act.play, "out")).catch(() => {}); // for a back mid-flight
    pend = r.act;
    run(r.act, st.gen, held);
  }

  const back = () => go({ type: "back" });
  const select = (id) => (m.controls[id] ? go({ type: "select", id }) : place());
  backBtn.addEventListener("click", back);
  document.addEventListener("keydown", (e) => { if (e.key === "Escape" && !backBtn.hidden) back(); });

  /** Merge live state ({led: {led_track_1: duty}, fader: {fader_1: v}, down: {play: true}, active: "fader_1"}) and redraw. active: the fader whose readout shows at home. */
  function set(patch) {
    for (const k in patch) k === "active" ? (live.active = patch.active) : Object.assign(live[k], patch[k]);
    place();
  }

  const label = (id) => m.controls[id]?.label || id.replace("_", " ");
  const isKey = (e) => e.key === "Enter" || e.key === " ";
  /** Momentary key: held while a pointer (captured, so one per finger) or Enter/Space is down. */
  function bindKey(b, key, h) {
    b.dataset.key = key;
    let down = false;
    const to = (d) => { if (d !== down) { down = d; h.press(key, d); } };
    b.addEventListener("pointerdown", (e) => {
      if (e.shiftKey) return select(key);
      b.setPointerCapture(e.pointerId);
      to(true);
    });
    b.addEventListener("pointerup", () => to(false));
    b.addEventListener("pointercancel", () => to(false));
    b.addEventListener("keydown", (e) => {
      if (!isKey(e)) return;
      e.preventDefault();
      e.stopPropagation(); // not also the page's Space = play shortcut
      if (e.shiftKey) return select(key);
      if (!e.repeat) to(true);
    });
    b.addEventListener("keyup", (e) => {
      if (!isKey(e)) return;
      e.preventDefault();
      e.stopPropagation();
      to(false);
    });
    b.addEventListener("blur", () => to(false));
  }
  /** Fader: drag along the knob-center travel (bottom = 0), or arrows/PageUp/PageDown/Home/End. */
  function bindFader(s, id, h) {
    const n = +id.slice(6), [, , , bh] = hb[id], pad = (hb[id][2] / 2) / (bh + hb[id][2]); // the hit area reaches half a knob past each end
    Object.assign(s, { tabIndex: 0 });
    s.dataset.id = id;
    s.setAttribute("role", "slider");
    s.setAttribute("aria-orientation", "vertical");
    s.setAttribute("aria-valuemin", "0");
    s.setAttribute("aria-valuemax", "100");
    const to = (v) => h.fader(n, Math.min(1, Math.max(0, Math.round(v * 100) / 100)));
    const drag = (e) => {
      const r = s.getBoundingClientRect(), p = pad * r.height;
      to(1 - (e.clientY - r.top - p) / (r.height - 2 * p));
    };
    s.addEventListener("pointerdown", (e) => {
      if (e.shiftKey) return select(id);
      s.setPointerCapture(e.pointerId);
      drag(e);
    });
    s.addEventListener("pointermove", (e) => { if (s.hasPointerCapture(e.pointerId)) drag(e); });
    s.addEventListener("focus", () => { live.active = id; place(); });
    s.addEventListener("blur", () => { live.active = null; place(); });
    const step = { ArrowUp: 0.05, ArrowRight: 0.05, ArrowDown: -0.05, ArrowLeft: -0.05, PageUp: 0.1, PageDown: -0.1 };
    s.addEventListener("keydown", (e) => {
      const v = live.fader[id] ?? 0;
      const nv = e.key in step ? v + step[e.key] : e.key === "Home" ? 0 : e.key === "End" ? 1 : null;
      if (e.shiftKey && e.key === "Enter") return select(id);
      if (nv === null) return;
      e.preventDefault();
      e.stopPropagation(); // arrows are also the page's rwd/fwd shortcuts
      to(nv);
    });
    s.addEventListener("keyup", (e) => { if (e.key in step || e.key === "Home" || e.key === "End") e.stopPropagation(); });
  }

  /** Make home the control surface. h: {press(key, down), fader(n, v)}. LEDs only glow. */
  function surface(h) {
    for (const [id, box] of Object.entries(hb)) {
      if (id.startsWith("led_") || !(id in m.controls)) continue;
      const fader = id.startsWith("fader_");
      const b = hits.appendChild(document.createElement(fader ? "div" : "button"));
      b.className = "hit";
      b.setAttribute("aria-label", label(id) + " on the unit");
      if (fader) {
        const [x, y, bw, bh] = box;
        at(b, [x, y - bw / 2, bw, bh + bw]);
        bindFader(b, id, h);
      } else {
        b.type = "button";
        at(b, box);
        bindKey(b, id, h);
      }
    }
    // the rocker is on the far side, out of the home view: two buttons beside the picture
    const rocker = div("rocker", el);
    for (const [key, text, aria] of [["rwd", "◀ R", "Rewind (rocker R)"], ["fwd", "F ▶", "Forward (rocker F)"]]) {
      const b = rocker.appendChild(Object.assign(document.createElement("button"), { type: "button", textContent: text }));
      b.setAttribute("aria-label", aria);
      bindKey(b, key, h);
    }
    place();
  }

  return { el, select, back, set, surface, state: () => st };
}
