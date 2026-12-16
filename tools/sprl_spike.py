#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Spike day-1 tests from the CLI: the twin of the device page's Console + spike tests tab.

  sprl_spike.py step STEP [--port P] [--run FILE] [--log FILE]
  sprl_spike.py selfwrite [--yes] [--port P] [--run FILE] [--log FILE]
  sprl_spike.py log [--run FILE] [--date D] [--unit U] [--sha S] [--via V] [--stock S] [--result R] [-o FILE]

STEP is `<step>.<action>`, numbered as on the device page (apps/spike/README.md "Day-1
procedure"). The step table is tools/web/device/spike-steps.json, the same file the page
reads. Each command opens the spike's port, sends that action's shell commands, prints what
came back and closes the port; there is no separate connect. Some actions reset or power off
the spike: replug or power it on as the printed hint says, then run the next one.

Captures add up in the run file (default spike-run.json); `log` prints the hardware log entry
(apps/spike/LOG-TEMPLATE.md) built from them, and `--log FILE` writes it after each action.
selfwrite writes the MOD1 marker into three of the spike's own flash pages: a dry run that
sends nothing unless --yes. Nothing here flashes or talks to the TE bootloader; only the spike
(1209:0005) or the port you name gets a byte.
Exit codes: 0 ok, 1 error, 2 no spike found.
"""
import argparse
import datetime
import json
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sprl_debug as dbg  # noqa: E402

STEPS_JSON = os.path.join(os.path.dirname(os.path.abspath(__file__)), "web", "device", "spike-steps.json")
SPIKE = (0x1209, 0x0005)   # apps/spike/prj.conf; spike.mjs USB
PROMPT = "spike> "         # CONFIG_SHELL_PROMPT_UART
REPLY_S, RESET_S = 30.0, 12.0   # as the page: wait for the prompt, or this long after a reset
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")

with open(STEPS_JSON, encoding="utf-8") as _f:
    TABLE = json.load(_f)
ACTIONS = {"%d.%d" % (s["n"], i + 1): a for s in TABLE["STEPS"] for i, a in enumerate(s["actions"])}
STEP_KEYS = [k for k, a in ACTIONS.items() if a.get("cmds") and not a.get("confirm")]
SELFWRITE = next(k for k, a in ACTIONS.items() if a.get("confirm"))


def clean(s):
    return ANSI.sub("", s).replace("\r", "")


def at_prompt(text):
    return clean(text).rstrip().endswith(PROMPT.rstrip())


def run(fd, cmd, resets):
    """Send one line; its output (echo first) once the prompt is back, the device goes away,
    or the time is up. As run() in device/page.mjs."""
    os.write(fd, (cmd + "\r").encode())
    rx, end = "", time.monotonic() + (RESET_S if resets else REPLY_S)
    while time.monotonic() < end:
        chunk = dbg.read_some(fd, 0.1)
        if chunk is None:
            break
        rx += chunk.decode(errors="replace")
        if not resets and len(rx) > len(cmd) and at_prompt(rx):
            break
    return re.sub(r"spike>$", "", clean(rx).rstrip())


def send_action(path, key, out=print):
    """One action's commands in order -> the capture text (each command's output after a prompt)."""
    a = ACTIONS[key]
    fd = dbg.open_tty(path)
    texts = []
    try:
        for i, cmd in enumerate(a["cmds"]):
            t = PROMPT + run(fd, cmd, a.get("resets") and i == len(a["cmds"]) - 1)
            out(t)
            texts.append(t.strip())
    finally:
        os.close(fd)
    if a.get("resets"):
        out("(the spike resets or powers off now; bring it back, then run the next action)")
    return "\n".join(texts)


def load_run(path):
    try:
        with open(path, encoding="utf-8") as f:
            caps = json.load(f).get("captures", {})
        return {k: v for k, v in caps.items() if isinstance(v, str)}
    except FileNotFoundError:
        return {}


def save_run(path, captures):
    with open(path, "w", encoding="utf-8") as f:
        json.dump({"captures": captures}, f, indent=1, ensure_ascii=False)


def _fence(s):
    return "```\n" + (s.strip() or "(empty)") + "\n```"


def log_entry(meta, captures):
    """The hardware log entry, the same text as logEntry() in device/spike.mjs."""
    out = ["### %s · %s · spike @ %s" % (meta.get("date") or "YYYY-MM-DD", meta.get("unit") or "U1", meta.get("sha") or "?"),
           "Flashed via: %s" % (meta.get("via") or "own client"),
           "Stock TE firmware version before flashing (spike only): %s" % (meta.get("stock") or "?"),
           "Result: %s" % (meta.get("result") or "boots"), ""]
    for label, parts in TABLE["SECTIONS"]:
        out.append(label + ":")
        for p in parts:
            if len(parts) > 1:
                out.append(p + ":")
            out.append(_fence(captures[p]) if captures.get(p) else "(not run)")
        out.append("")
    out += [TABLE["CONCLUSIONS"], ""]
    return "\n".join(out)


def pick_port(port):
    if port:
        return port
    hits = dbg.find_ports({SPIKE})
    if len(hits) > 1:
        raise dbg.DeviceError("more than one spike: %s; pass --port" % hits)
    return hits[0] if hits else None


def do_action(a, key):
    act = ACTIONS[key]
    if act.get("say"):
        print("first: " + act["say"], file=sys.stderr)
    port = pick_port(a.port)
    if not port:
        print("no spike (%04x:%04x) found; pass --port" % SPIKE, file=sys.stderr)
        return 2
    text = send_action(port, key)
    for i, t in enumerate(act.get("then", []), 1):
        print("then %d. %s" % (i, t), file=sys.stderr)
    caps = load_run(a.run)
    caps[act["part"]] = (caps[act["part"]] + "\n" if caps.get(act["part"]) else "") + text.strip()
    save_run(a.run, caps)
    print("captured under %r in %s" % (act["part"], a.run), file=sys.stderr)
    if a.log:
        with open(a.log, "w", encoding="utf-8") as f:
            f.write(log_entry({"date": datetime.date.today().isoformat()}, caps))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog="sprl spike", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--port", help="serial device (default: find the spike, 1209:0005)")
    common.add_argument("--run", default="spike-run.json", help="captures so far (default: spike-run.json)")
    common.add_argument("--log", help="also write the log entry here after the action")
    s = sub.add_parser("step", parents=[common], help="send one day-1 action and capture its output")
    s.add_argument("step", choices=STEP_KEYS, metavar="STEP", help="step.action, e.g. 2.1 (%s)" % ", ".join(STEP_KEYS))
    w = sub.add_parser("selfwrite", parents=[common], help="write the MOD1 marker into the spike's own flash (dry run unless --yes)")
    w.add_argument("--yes", action="store_true", help="really send `spike selfwrite`")
    g = sub.add_parser("log", help="print the hardware log entry from the run file")
    g.add_argument("--run", default="spike-run.json", help="captures (default: spike-run.json)")
    for k, d in (("date", "today"), ("unit", "U1"), ("sha", "?"), ("via", "own client"), ("stock", "?"), ("result", "boots")):
        g.add_argument("--" + k, help="log header field (default: %s)" % d)
    g.add_argument("-o", "--output", help="write here instead of stdout")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "log":
            meta = {k: getattr(a, k) for k in ("date", "unit", "sha", "via", "stock", "result")}
            meta["date"] = meta["date"] or datetime.date.today().isoformat()
            text = log_entry(meta, load_run(a.run))
            if a.output:
                with open(a.output, "w", encoding="utf-8") as f:
                    f.write(text)
            else:
                sys.stdout.write(text)
            return 0
        if a.cmd == "selfwrite" and not a.yes:
            print("dry run: would send %s to the spike.\n%s\nNothing was sent. Rerun with --yes to do it."
                  % (", ".join(ACTIONS[SELFWRITE]["cmds"]), ACTIONS[SELFWRITE]["confirm"]))
            return 0
        return do_action(a, SELFWRITE if a.cmd == "selfwrite" else a.step)
    except (OSError, ValueError, dbg.DeviceError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
