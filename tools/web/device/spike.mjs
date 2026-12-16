// SPDX-License-Identifier: Apache-2.0
// Spike day-1 runner data: the steps of apps/spike/README.md "Day-1 procedure" 2-8 and the
// hardware log entry they fill (apps/spike/LOG-TEMPLATE.md). No DOM. Tested by tools/web/test/run.mjs (every command
// is registered in apps/spike/src; every section matches the log template).

export const USB = { usbVendorId: 0x1209, usbProductId: 0x0005 }; // apps/spike/prj.conf
export const PROMPT = "spike> "; // CONFIG_SHELL_PROMPT_UART

/** True only for a Web Serial port whose USB id is exactly `usb`. Nothing else gets a byte. */
export function isPort(port, usb) {
  const i = port?.getInfo?.() ?? {};
  return i.usbVendorId === usb.usbVendorId && i.usbProductId === usb.usbProductId;
}

// The step table lives in spike-steps.json, shared with the CLI twin (tools/sprl_spike.py).
// SECTIONS: LOG-TEMPLATE.md lines, in order; `parts` = the captures under each line.
// STEPS[].actions[]: `say` (what to do first), `cmds` sent in order, output captured under `part`,
// `then` (numbered: what to do after the command).
// `resets`: the last command resets or powers off the device (reconnect afterwards).
// `confirm`: asked before sending. `note`: a button that appends this text instead of sending.
import T from "./spike-steps.json" with { type: "json" };
export const { SECTIONS, CONCLUSIONS, STEPS } = T;

/** Shell output as text: no ANSI escapes, no CRs. */
export const clean = (s) => s.replace(/\x1b\[[0-9;?]*[A-Za-z]/g, "").replace(/\r/g, "");

/**
 * Shell output -> colored runs for the console. SGR codes (ESC[...m) set the style: bold (1/22),
 * foreground 30-37 / 90-97 / 39, reset 0 or empty. Every other escape (cursor moves, line clears)
 * is dropped, and so are CRs. `st` carries the style across reads; returns { runs: [{text, cls}], st }.
 * cls: "" or space-joined "ansi-b" / "ansi-N" (N = 0-7, bright folded onto normal).
 */
export function ansi(text, st = { bold: false, fg: -1 }) {
  const runs = [], push = (t) => {
    t = t.replace(/\r/g, "");
    if (!t) return;
    const cls = [st.bold && "ansi-b", st.fg >= 0 && `ansi-${st.fg}`].filter(Boolean).join(" ");
    const last = runs[runs.length - 1];
    if (last && last.cls === cls) last.text += t; else runs.push({ text: t, cls });
  };
  const re = /\x1b\[([0-9;?]*)([A-Za-z])/g;
  let at = 0;
  for (let m; (m = re.exec(text));) {
    push(text.slice(at, m.index));
    at = re.lastIndex;
    if (m[2] !== "m") continue;
    for (const p of (m[1] || "0").split(";").map(Number)) {
      if (p === 0) st = { bold: false, fg: -1 };
      else if (p === 1) st = { ...st, bold: true };
      else if (p === 22) st = { ...st, bold: false };
      else if (p === 39) st = { ...st, fg: -1 };
      else if ((p >= 30 && p <= 37) || (p >= 90 && p <= 97)) st = { ...st, fg: p % 10 };
    }
  }
  push(text.slice(at));
  return { runs, st };
}

/** True once `text` (output after sending a command) ends at a fresh prompt. */
export const atPrompt = (text) => clean(text).trimEnd().endsWith(PROMPT.trimEnd());

const fence = (s) => "```\n" + (s.trim() || "(empty)") + "\n```";

/** The hardware log entry (apps/spike/LOG-TEMPLATE.md). meta: {date, unit, sha, via, stock, result}; captures: {part: text}. */
export function logEntry(meta, captures) {
  const out = [
    `### ${meta.date || "YYYY-MM-DD"} · ${meta.unit || "U1"} · spike @ ${meta.sha || "?"}`,
    `Flashed via: ${meta.via || "own client"}`,
    `Stock TE firmware version before flashing (spike only): ${meta.stock || "?"}`,
    `Result: ${meta.result || "boots"}`,
    "",
  ];
  for (const [label, parts] of SECTIONS) {
    out.push(`${label}:`);
    for (const p of parts) {
      if (parts.length > 1) out.push(`${p}:`);
      out.push(captures[p] ? fence(captures[p]) : "(not run)");
    }
    out.push("");
  }
  out.push(CONCLUSIONS, "");
  return out.join("\n");
}
