// SPDX-License-Identifier: Apache-2.0
// The agent window's logic, no DOM (tools/web/test/run.mjs runs it in node): the SSE parser, the
// feed reducer and the text of the status panel and the approval dialog. page.mjs owns the DOM.
// Everything shown comes from the agent server (tools/sprl_agent.py control channel); the agent's
// own text appears only as its labeled claim.

export const MAX_CALLS = 200;

/** SSE text received so far -> { events, rest }. Frames are "data: <json>\n\n"; ": ping" and
 *  unparsable frames are skipped; rest is the unfinished tail to prepend to the next chunk. */
export function parseSSE(buf) {
  const frames = buf.replace(/\r\n/g, "\n").split("\n\n");
  const rest = frames.pop(), events = [];
  for (const f of frames) {
    const data = f.split("\n").filter((l) => l.startsWith("data:")).map((l) => l.slice(5).replace(/^ /, "")).join("\n");
    if (!data) continue;
    try {
      events.push(JSON.parse(data));
    } catch { /* not ours */ }
  }
  return { events, rest };
}

/** reach: "unknown" (first look), "up", "down" (no server: show how to start one). */
export const initial = () => ({ reach: "unknown", server: null, stopped: false, calls: [], pending: [] });

const callKey = (ev) => (ev.call != null ? `c${ev.call}` : `s${ev.seq}`);

function upsert(calls, key, patch) {
  const i = calls.findIndex((c) => c.key === key);
  if (i < 0) return [{ key, ...patch }, ...calls].slice(0, MAX_CALLS); // newest first
  const out = calls.slice();
  out[i] = { ...calls[i], ...patch };
  return out;
}

/** "waiting for approval" | "running" | the outcome decision, with ok / error. */
function status(ev) {
  if (ev.phase === "ask") return "waiting for approval";
  if (ev.phase === "intent") return "running";
  if (ev.error) return ev.error.startsWith(ev.decision) ? ev.error : `${ev.decision}: ${ev.error}`;
  return ev.ok === false ? `${ev.decision}: failed` : ev.decision === "dry-run" ? "dry run done" : `${ev.decision}: ok`;
}

/**
 * One event -> the next state. Events: the server's feed lines ({type: audit | approval | decision
 * | result}), plus {type: "state", state} from GET /agent/state and {type: "down"}.
 */
export function reduce(st, ev) {
  switch (ev.type) {
    case "state": {
      const s = ev.state, have = new Set(s.pending.map((p) => p.id));
      // pending: the server's list, in our order; ones the stream already showed keep their place
      const pending = [...st.pending.filter((p) => have.has(p.id)), ...s.pending.filter((p) => !st.pending.some((q) => q.id === p.id))];
      return { ...st, reach: "up", server: s, stopped: s.stopped, pending };
    }
    case "down":
      return { ...st, reach: "down", server: null, pending: [] };
    case "approval":
      if (st.pending.some((p) => p.id === ev.id)) return st;
      return { ...st, pending: [...st.pending, ev],
        calls: ev.call != null ? upsert(st.calls, callKey(ev), { status: "waiting for approval", approval: ev.id }) : st.calls };
    case "decision":
      return { ...st, pending: st.pending.filter((p) => p.id !== ev.id),
        calls: ev.call != null ? upsert(st.calls, callKey(ev), { approved: ev.decision, approver: ev.approver }) : st.calls };
    case "result":
      return ev.call != null ? { ...st, calls: upsert(st.calls, callKey(ev), { result: ev.result }) } : st;
    case "audit":
      if (ev.event) { // stop / resume
        return { ...st, stopped: ev.event === "stop",
          calls: upsert(st.calls, callKey(ev), { ts: ev.ts, tool: ev.event === "stop" ? "stopped" : "resumed", tier: "", channel: ev.channel, args: {}, status: ev.event, kind: "event" }) };
      }
      return { ...st, calls: upsert(st.calls, callKey(ev), {
        ts: st.calls.find((c) => c.key === callKey(ev))?.ts ?? ev.ts, tool: ev.tool, tier: ev.tier, channel: ev.channel,
        args: ev.args || {}, status: status(ev), decision: ev.decision, ok: ev.ok, error: ev.error, ms: ev.ms, approver: ev.approver,
        done: ev.phase === "outcome" }) };
    default:
      return st;
  }
}

/** ts (seconds) -> "HH:MM:SS", local time. */
export const fmtTime = (ts) => (ts ? new Date(ts * 1000).toTimeString().slice(0, 8) : "");

const short = (v) => {
  if (v && typeof v === "object" && !Array.isArray(v) && "path" in v) return v.path.split("/").pop() + (v.sha256 ? ` (${v.sha256.slice(0, 8)})` : "");
  if (Array.isArray(v)) return `[${v.map(short).join(" ")}]`;
  return typeof v === "string" ? v : JSON.stringify(v);
};

/** args -> "k=v, k=v", file args as name + sha prefix, cut to n characters. */
export function argsSummary(args, n = 96) {
  const s = Object.entries(args || {}).map(([k, v]) => `${k === "reason" ? "agent's claim" : k}=${short(v)}`).join(", ");
  return s.length > n ? `${s.slice(0, n - 1)}…` : s;
}

/** The status panel: [[label, value]]. */
export function statusRows(server) {
  if (!server) return [];
  return [
    ["target", server.target === "sim" ? "sim (virtual SP-1)" : `${server.target} (real device)`],
    ["flags", server.allow.length ? server.allow.map((a) => `--allow ${a}`).join(" ") : "none (device writes ask)"],
    ["approver", server.approvers > 0 ? `attached (${server.approvers})` : "none"],
    ["state", server.stopped ? "stopped" : server.busy ? "busy: a call is running" : "idle"],
    ["jobs", server.jobs.filter((j) => !j.closed).map((j) => j.handle).join(" ") || "none"],
    ["pid", String(server.pid)],
  ];
}

const fact = (v) => (typeof v === "string" || typeof v === "number" ? String(v) : JSON.stringify(v));

/** An approval request -> confirmDialog() options. The facts are the server's; the agent's reason
 *  is shown last and labeled as its claim. Destructive: the typed word gates Confirm. */
export function approvalDialog(req) {
  const facts = Object.entries(req.facts || {}).filter(([k, v]) => !(k === "warning" && v === req.warning)) // shown once, above
    .sort(([a], [b]) => a.localeCompare(b)).map(([k, v]) => [k, fact(v)]);
  if (req.agent_claim) facts.push(["agent's claim (not checked)", req.agent_claim]);
  return {
    title: `approve ${req.tool}?`,
    text: `The agent asks to run ${req.tool} (${req.tier}) for real. The facts below are the server's own.`,
    warning: req.warning || "", typed: req.typed_word || "", facts,
    ok: req.typed_word ? "Approve and flash" : "Approve", tier: req.tier || "",
  };
}

/** confirmDialog()'s answer -> the POST /agent/decide body. The server compares the typed word. */
export function decideBody(req, answer) {
  if (!answer) return { id: req.id, allow: false, via: "studio" };
  return { id: req.id, allow: true, via: "studio", ...(req.typed_word ? { typed: typeof answer === "string" ? answer : "" } : {}) };
}
