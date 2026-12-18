// SPDX-License-Identifier: Apache-2.0
// Pure helpers for the device page's studio panels (USB status strip, launcher slot list).
// No DOM, no Web Serial: node tests import this file (tools/web/test/run.mjs).
import { USB as BOOTLOADER } from "./flash.mjs";
import { USB as SPIKE } from "./spike.mjs";

/** USB id -> what is running. Same ids as te_flash.py, sprl_install.py, sprl_debug.py, apps/*. */
export const USB_MODES = [
  [BOOTLOADER.usbVendorId, BOOTLOADER.usbProductId, "bootloader"], // 2367:1701, TE bootloader
  [0x1209, 0x5370, "installer"], // sprl.js USB_VID/USB_PID (CONTRACTS §6)
  [SPIKE.usbVendorId, SPIKE.usbProductId, "spike / emmcbench"], // 1209:0005, shared by the spike and emmcbench
  [0x1209, 0x726c, "debug"], // sprl_debug.py DEBUG_KIT (CONTRACTS §8)
  [0x1209, 0x0001, "midi"], // apps/midi, and sp1-midi (ericlewis) it is ported from
];

/** A port's getInfo() -> mode name, or null for anything else. */
export function usbMode(info) {
  const m = USB_MODES.find(([v, p]) => info && info.usbVendorId === v && info.usbProductId === p);
  return m ? m[2] : null;
}

/** getInfo() of every permitted port -> the strip's {usb, mode}. Unknown devices don't count. */
export function usbStrip(infos) {
  const modes = [...new Set(infos.map(usbMode).filter(Boolean))];
  return modes.length ? { usb: "connected", mode: modes.join(" + ") } : { usb: "none", mode: "--" };
}

export const PER_PAGE = 8;

/** LIST result (array, null = empty slot) -> one page of rows {n, label, empty}; page is clamped.
 *  With `trusted` (trustSet()), a filled slot's label ends in its trustLabel(). */
export function slotPage(slots, page, trusted) {
  const pages = Math.max(1, Math.ceil(slots.length / PER_PAGE));
  const p = Math.min(pages - 1, Math.max(0, page | 0));
  const rows = slots.slice(p * PER_PAGE, (p + 1) * PER_PAGE).map((e, i) => {
    const n = p * PER_PAGE + i;
    const trust = e && trusted ? ` · ${trustLabel(trusted, e.sha256)}` : "";
    return { n, empty: !e, label: `slot ${n}: ${e ? `${e.name} ${e.version}${trust}` : "empty"}` };
  });
  return { page: p, pages, rows };
}

// ---- mod slots (installer MOD_LIST, CONTRACTS §6/§9) ---------------------------------------------
/** MOD_LIST result (15, null = empty) -> rows {n, label, empty}. */
export const modRows = (mods) => mods.map((e, n) => ({
  n, empty: !e, label: `mod ${n}: ${e ? `${e.name} · ${e.size.toLocaleString("en-US")} b · ${e.permissions.join(", ") || "no permissions"}` : "empty"}`,
}));

/** Where "send to device" puts a mod: the slot already holding a mod of the same name (a new
 *  version replaces it, and keeps its store), else the lowest empty one; -1 = all 15 in use. */
export function modSlotFor(mods, name) {
  const same = mods.findIndex((e) => e && e.name === name);
  return same >= 0 ? same : mods.findIndex((e) => !e);
}

// ---- device health (installer STATUS, CONTRACTS §6) ------------------------------------------------
// CONTRACTS §2c RESETREAS bits; none set = power-on. Same table as sprl_install.py RESET_BITS (lowercase here).
export const RESET_BITS = [[0, "pin reset"], [1, "watchdog (dog)"], [2, "soft reset (sreq)"], [3, "lockup"],
  [16, "wake from off by gpio (function)"], [17, "wake by lpcomp"], [18, "debug interface"], [19, "wake by nfc"],
  [20, "wake from off by vbus (usb)"]];
const UNKNOWN_SLOT = 0xFFFFFFFF, FLASH_CYCLES = 10000;

export const resetCause = (r) => RESET_BITS.filter(([b]) => (r >>> b) & 1).map(([, n]) => n).join(", ") || "power-on";

/** SPRL.status() result -> [label, value] rows for the device information list; null = an installer
 *  without STATUS (older than 0.3.0). */
export function healthRows(s) {
  if (!s) return [["health", "update the installer to see this"]];
  const slot = (v) => (v === UNKNOWN_SLOT ? "unknown" : String(v));
  const h = s.handoff_valid, ls = s.lstate_valid;
  return [
    ["last reset", h ? `${resetCause(s.boot_reason)} (resetreas 0x${(s.boot_reason >>> 0).toString(16).padStart(8, "0")})`
      : "unknown (no handoff block from the launcher)"],
    ["booted slot", h ? slot(s.image_slot) : "unknown"],
    ["launcher slot", ls ? slot(s.selected_slot) : "unknown (no launcher state)"],
    ["flash wear", ls ? `${s.swap_count} of ~${FLASH_CYCLES} app-area erase cycles used` : "unknown (no launcher state)"],
  ];
}

// ---- recovery walkthrough (flash tab): a frozen device -> b off + bootloader -> c flash -> d erase untested.
// The page sees only two things: a bootloader port it may use (2367:1701) and a finished flash.
// Steps a and b can't be observed, so a lost port (the 60 s window passed) only sends c back to b.
export const RECOVERY_STEPS = ["a", "b", "c", "d"];

/** step + event ("port" | "gone" | "flashed") -> the next step. */
export function recoveryStep(step, event) {
  if (event === "port") return "c";
  if (event === "flashed") return "d";
  if (event === "gone" && step === "c") return "b";
  return step;
}

// ---- slot trust: has this exact image (header sha256) run on real hardware? ----------------------
// Sources: tools/web/assets/verified.json (tracked; sprl_install.py reads the same file) and the
// user's own marks in localStorage under MARKS_KEY. Both are arrays of {sha256, name, version, date, note}.
export const MARKS_KEY = "sprl.verified";
export const UNTESTED_WORD = "UNTESTED";

/** Any number of entry lists -> Set of lowercase sha256. Malformed entries are skipped. */
export function trustSet(...lists) {
  return new Set(lists.flat().filter((e) => e && /^[0-9a-f]{64}$/i.test(e.sha256)).map((e) => e.sha256.toLowerCase()));
}

export const trustLabel = (trusted, sha) => (trusted.has(String(sha).toLowerCase()) ? "run on hardware" : "untested");

/** The user's marks + one more (same sha replaced). date: YYYY-MM-DD. */
export function addMark(marks, { sha256, name, version }, date) {
  return [...removeMark(marks, sha256), { sha256: sha256.toLowerCase(), name, version, date, note: "marked in the studio" }];
}

export const removeMark = (marks, sha) => marks.filter((e) => e.sha256 !== String(sha).toLowerCase());

/** localStorage text -> marks array ([] for nothing or junk). */
export function parseMarks(text) {
  try {
    const m = JSON.parse(text ?? "[]");
    return Array.isArray(m) ? m.filter((e) => trustSet([e]).size) : [];
  } catch {
    return [];
  }
}

/** What the typed confirm says before an untested image is installed or started. */
export const untestedText = (what) => `${what} has not run on hardware. if it freezes, hold function up to ~13 s to ` +
  "restart into the launcher menu; if that fails, the battery must be unplugged.";
