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

// LOG-TEMPLATE.md lines, in order; `parts` = the captures under each line.
export const SECTIONS = [
  ["first boot (`spike all`)", ["first boot"]],
  ["T4 after flash 1 (`spike ff000 full`)", ["T4 after flash 1"]],
  ["T8 VBUS wake (`spike t0`)", ["T8 VBUS wake"]],
  ["T8 Function wake (`spike t0`)", ["T8 Function wake"]],
  ["T6 no key / Fn+Play / Play / Fn+Track1 (`spike boottiming` each)", ["T6 no key", "T6 Fn+Play", "T6 Play", "T6 Fn+Track1"]],
  ["T2/T3 soft / WDT / SYSTEM_OFF (`spike ramcheck` each)", ["T2/T3 soft", "T2/T3 WDT", "T2/T3 SYSTEM_OFF"]],
  ["idle 5 min (optional: `kernel uptime`, `spike t0`)", ["idle 5 min"]],
  ["T1 selfwrite + reboot (`spike selfwrite`, then `spike all` or \"stuck in bootloader\")", ["T1 selfwrite + reboot"]],
  ["T1 via SYSTEM_OFF + Function (`spike all`)", ["T1 via SYSTEM_OFF + Function"]],
  ["T4 after flash 2 (`spike ff000 full`)", ["T4 after flash 2"]],
];

export const CONCLUSIONS = `Conclusions:
LF source left running = ?        (first boot, \`LFCLK\` line)
VBUS wake shows VBUS, not OFF = ? (T8)
S1 bootloader runs a changed image = ?  S2 self-write works = ?
S3 GPREGRET2 survives soft/WDT/OFF = ?/?/?   RAM survives = ?/?/? (handoff block ?/?/?)
S4 ladder settle ms = ?   Fn+Play readable within 150 ms = ?
T4 0xFF000 changes on a web flash = ?   T5 APPROTECT/NFCPINS = ?   T7 SEC_COUNT / block 0 = ?`;

// An action: `say` (what to do first), `cmds` sent in order, output captured under `part`.
// `resets`: the last command resets or powers off the device (reconnect afterwards).
// `confirm`: asked before sending. `note`: a button that appends this text instead of sending.
const off = (part, say) => ({ part, cmds: ["spike off"], resets: true, say });
const T6 = [["T6 no key", "no other key"], ["T6 Fn+Play", "Play (Function + Play)"], ["T6 Play", "Play alone"],
  ["T6 Fn+Track1", "Track 1 (Function + Track 1)"]];
export const STEPS = [
  { n: 2, title: "First boot", actions: [
    { part: "first boot", cmds: ["spike all"], say: "Straight after the flash: Play 1 LED blinks, Track 1 LED lit. " +
      "Connect, then run this before anything else (it is the only boot right after the bootloader's post-flash reset)." },
    { part: "T4 after flash 1", cmds: ["spike ff000 full"] },
  ] },
  { n: 3, title: "T8: wake source", actions: [
    off("T8 VBUS wake", "After `spike off`: unplug USB, wait 5 s, plug USB back in, then Reconnect."),
    { part: "T8 VBUS wake", cmds: ["spike t0"], say: "Expect VBUS." },
    off("T8 Function wake", "After `spike off`: unplug USB, press Function, plug USB in, then Reconnect."),
    { part: "T8 Function wake", cmds: ["spike t0"], say: "Expect OFF." },
  ] },
  { n: 4, title: "T6 / S4: boot timing per key combo", actions: T6.flatMap(([part, keys]) => [
    off(part, `After \`spike off\`: unplug USB, hold ${keys}, press Function to ` +
      "power on, keep holding ~1 s, release, plug USB in, then Reconnect."),
    { part, cmds: ["spike boottiming"] },
  ]) },
  { n: 5, title: "T2/T3: RAM and GPREGRET2 across three reset types", actions: [
    { part: "T2/T3 soft", cmds: ["spike ramfill", "spike reboot"], resets: true, say: "Soft reset: wait for it to come back, then Reconnect." },
    { part: "T2/T3 soft", cmds: ["spike ramcheck"] },
    { part: "T2/T3 WDT", cmds: ["spike ramfill", "spike wdtreset"], resets: true, say: "WDT reset takes about 5 s, then Reconnect." },
    { part: "T2/T3 WDT", cmds: ["spike ramcheck"] },
    { part: "T2/T3 SYSTEM_OFF", cmds: ["spike ramfill", "spike off"], resets: true, say: "After it powers off: press Function, then Reconnect." },
    { part: "T2/T3 SYSTEM_OFF", cmds: ["spike ramcheck"], say: "SYSTEM_OFF normally loses RAM, so a `-` map is expected." },
  ] },
  { n: 6, title: "Optional: idle 5 min on battery", actions: [
    { part: "idle 5 min", cmds: ["kernel uptime", "spike t0"], say: "Optional. Unplug USB, leave it idle 5 min on battery, " +
      "plug USB in, Reconnect, then run. An uptime under 5 min means something reset it." },
  ] },
  { n: 7, title: "T1 / S1+S2: self-write (writes its own flash)", actions: [
    { part: "T1 selfwrite + reboot", cmds: ["spike selfwrite"], say: "All three PASS = S2 PASS.",
      confirm: "spike selfwrite writes the MOD1 marker into three of the spike's OWN flash pages " +
        "(it refuses any other page). Nothing else is written. Continue?" },
    { part: "T1 selfwrite + reboot", cmds: ["spike reboot"], resets: true,
      say: "Back with Track 1+2 lit: Reconnect and run the next action. Stuck in the bootloader " +
        "(Track 1 LED only, USB 2367:1701) = S1 FAIL: record it below, then reflash zephyr.bin in the Flash tab." },
    { part: "T1 selfwrite + reboot", cmds: ["spike all"], say: "Look for `T1 ... MOD1 ... S1 PASS`." },
    { part: "T1 selfwrite + reboot", note: "stuck in bootloader (S1 FAIL); reflashed zephyr.bin" },
    off("T1 via SYSTEM_OFF + Function", "Only if it passed. After `spike off`: press Function, then Reconnect."),
    { part: "T1 via SYSTEM_OFF + Function", cmds: ["spike all"] },
  ] },
  { n: 8, title: "T4 after a second flash", actions: [
    { part: "T4 after flash 2", cmds: ["spike ff000 full"], say: "Reflash the same zephyr.bin in the Flash tab first, " +
      "then Reconnect here. Same crc32 as step 2 = the web flash doesn't rewrite 0xFF000; the T1 markers are back to ORIG." },
  ] },
];

/** Shell output as text: no ANSI escapes, no CRs. */
export const clean = (s) => s.replace(/\x1b\[[0-9;?]*[A-Za-z]/g, "").replace(/\r/g, "");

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
