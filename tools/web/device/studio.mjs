// SPDX-License-Identifier: Apache-2.0
// Pure helpers for the device page's studio panels (USB status strip, launcher slot list).
// No DOM, no Web Serial: node tests import this file (tools/web/test/run.mjs).
import { USB as BOOTLOADER } from "./flash.mjs";
import { USB as SPIKE } from "./spike.mjs";

/** USB id -> what is running. Same ids as te_flash.py, sprl_install.py, sprl_debug.py, apps/*. */
export const USB_MODES = [
  [BOOTLOADER.usbVendorId, BOOTLOADER.usbProductId, "bootloader"], // 2367:1701, TE bootloader
  [0x1209, 0x5370, "installer"], // sprl.js USB_VID/USB_PID (CONTRACTS §6)
  [SPIKE.usbVendorId, SPIKE.usbProductId, "spike"], // 1209:0005
  [0x1209, 0x726c, "debug"], // sprl_debug.py DEBUG_KIT (CONTRACTS §8)
  [0x1209, 0x0001, "midi"], // sp1-midi (ericlewis), app/main.cpp SP_USB_PID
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

/** LIST result (array, null = empty slot) -> one page of rows {n, label, empty}; page is clamped. */
export function slotPage(slots, page) {
  const pages = Math.max(1, Math.ceil(slots.length / PER_PAGE));
  const p = Math.min(pages - 1, Math.max(0, page | 0));
  const rows = slots.slice(p * PER_PAGE, (p + 1) * PER_PAGE).map((e, i) => {
    const n = p * PER_PAGE + i;
    return { n, empty: !e, label: `slot ${n}: ${e ? `${e.name} ${e.version}` : "empty"}` };
  });
  return { page: p, pages, rows };
}
