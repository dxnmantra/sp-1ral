#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Virtual SP-1 host side: preview server and recorded traces (docs/CONTRACTS.md §7).

  sprl_sim.py serve EXE [--sim-dir D] [--http-port N] [--headless] [--no-rt] [--record T.sprltrace]
  sprl_sim.py record EXE -o T.sprltrace [--inputs IN.jsonl] [--ms N] [--app NAME]
  sprl_sim.py replay T.sprltrace [--exe EXE]
  sprl_sim.py press KEY [--up] [--sim-dir D]      (sprl sim press: the preview's key, from the CLI)
  sprl_sim.py fader N V [--sim-dir D]             (sprl sim fader: fader N 1-4 to V 0..1)

serve: starts the sim (real time), writes D/run.json {"pid","pty","sock","http"} and serves
on 127.0.0.1 only: GET / (preview page), GET /preview/*, /editors/*, /catalog/*, /device/*, /assets/*, /sprl.js (tools/web; nothing else,
no listings), GET /events (Server-Sent Events, one bridge line per event), POST /input (one
§7 input as JSON), POST /trace (live recording: ends it, replies with the trace of the
session from boot). Requests whose Host or Origin is not this server get 403. Never opens a
browser. --headless also prints every bridge line to stdout. Ctrl-C, SIGTERM and SIGHUP stop
the sim and remove run.json; with --record the live trace is written first.
press/fader: POST /input to the running sim found by its run.json (--sim-dir, $SPRL_SIM_DIR,
else the one live build/*-sim/sprl-sim).
record/replay: --no-rt, inputs sent with "at", trace format in tests/sim/traces/README.md.
Stdlib only. Touches no device.
"""
import argparse
import glob
import http.client
import json
import math
import os
import re
import shutil
import signal
import sys
import tempfile
import threading
import time
import urllib.parse
import zlib
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
WEB = os.path.join(HERE, "web")
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "tests", "sim"))
from simlib import Sim  # noqa: E402

TICK_MS = 10        # native_sim kernel tick; replay time tolerance
DUTY_TOL = 0.02     # replay duty tolerance
MAX_INPUTS = 32     # the bridge holds at most 32 waiting lines (§7)
SERVED = ("preview", "editors", "catalog", "device", "assets", "agent", "sp-1ll")   # the only tools/web dirs served; nothing else, no listings
SERVED_FILES = ("sprl.js",)   # plus these tools/web files: the installer protocol, for the device page
KEYS = ("track_1", "track_2", "track_3", "track_4", "play", "rwd", "fwd", "vol_down", "vol_up", "fn")


def _num(v, lo, hi):
    return isinstance(v, (int, float)) and not isinstance(v, bool) and lo <= v <= hi


def input_error(o):
    """None if o is one valid §7 input line, else the reason."""
    if not isinstance(o, dict):
        return "not an object"
    o = dict(o)
    at = o.pop("at", 0)
    if not (isinstance(at, int) and not isinstance(at, bool) and at >= 0):
        return "at: whole sim ms >= 0"
    if len(json.dumps(o)) >= 120:
        return "line too long"
    keys = set(o)
    if keys == {"key", "down"}:
        return None if o["key"] in KEYS and isinstance(o["down"], bool) else "key/down"
    if keys == {"fader", "v"}:
        return None if o["fader"] in (1, 2, 3, 4) and _num(o["v"], 0, 1) else "fader 1..4, v 0..1"
    if keys == {"batt_mv"}:
        return None if _num(o["batt_mv"], 0, 3300) else "batt_mv 0..3300"
    return None if not keys else "unknown input"


# ---- preview server ----------------------------------------------------------------------------
class Handler(SimpleHTTPRequestHandler):
    extensions_map = {**SimpleHTTPRequestHandler.extensions_map, ".woff2": "font/woff2"}   # the bundled fonts

    def __init__(self, *a, **kw):
        super().__init__(*a, directory=WEB, **kw)

    def log_message(self, *a):
        pass

    def _local(self):
        """Host must be this server (DNS rebinding); Origin, if sent, too (cross-site POST)."""
        port = self.server.server_address[1]
        hosts = {"127.0.0.1:%d" % port, "localhost:%d" % port}
        origin = self.headers.get("Origin")
        if self.headers.get("Host") in hosts and (origin is None or origin in {"http://" + h for h in hosts}):
            return True
        self.send_error(403, "cross-origin request refused")
        return False

    def send_head(self):   # every file GET/HEAD
        if not self._local():
            return None
        if self.path in ("/", "/index.html"):
            self.path = "/preview/index.html"
        elif self.path.partition("?")[0].endswith("/"):   # a dir: its index.html, never a listing
            p, sep, q = self.path.partition("?")
            self.path = p + "index.html" + sep + q
        p = self.translate_path(self.path)   # normalised: no "..", no query
        ok = any(p.startswith(os.path.join(WEB, d, "")) for d in SERVED) or p in [os.path.join(WEB, f) for f in SERVED_FILES]
        if not (os.path.isfile(p) and ok):
            self.send_error(404)
            return None
        return super().send_head()   # files only, so never a listing

    def do_GET(self):
        if self.path != "/events" or self.server.sim is None:   # no sim (`web`): /events is a 404
            return super().do_GET()
        if not self._local():
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        sim, i = self.server.sim, 0
        try:
            while True:
                new = sim.events[i:]
                i += len(new)
                for e in new:
                    self.wfile.write(b"data: " + json.dumps(e).encode() + b"\n\n")
                if new:
                    self.wfile.flush()
                if sim.closed and i == len(sim.events):
                    self.wfile.write(b"event: end\ndata: {}\n\n")
                    return
                time.sleep(0.05)   # polls the event list; a condition wait if it ever matters
        except OSError:
            pass

    def _reply(self, code, msg):
        body = (json.dumps({"error": msg}) if msg else "").encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        if not self._local():
            return
        rec = getattr(self.server, "rec", None)
        if self.path == "/trace" and rec and self.server.sim:
            lines = live_trace(self.server)
            body = "".join(json.dumps(l) + "\n" for l in lines).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/x-ndjson")
            self.send_header("Content-Disposition", 'attachment; filename="%s.sprltrace"' % lines[0]["app"])
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path != "/input":
            return self._reply(404, "POST /input only")
        if self.headers.get("Content-Type", "").split(";")[0].strip() != "application/json":
            return self._reply(415, "Content-Type must be application/json")
        try:
            n = int(self.headers.get("Content-Length", ""))
        except ValueError:
            return self._reply(400, "bad or missing Content-Length")
        if not 0 < n <= 511:   # the bridge's line limit (§7); never reads more
            return self._reply(413, "body must be 1..511 bytes")
        try:
            o = json.loads(self.rfile.read(n))
        except ValueError:
            o = None
        err = input_error(o)
        if err:
            return self._reply(400, err)
        if rec and self.server.sim:
            o = rec.stamp(o)
        try:
            self.server.sim.send(o)
        except (OSError, AttributeError):   # AttributeError: no sim (`web`)
            return self._reply(503, "sim not running")
        self._reply(204, None)


def find_pty(sim_dir, timeout_s=2.0):
    """The uart pty native_sim prints at boot ("connected to pseudotty: PATH"), or None."""
    end = time.monotonic() + timeout_s
    while time.monotonic() < end:
        try:
            with open(os.path.join(sim_dir, "sim.log"), errors="replace") as f:
                m = re.search(r"connected to pseudotty: (\S+)", f.read())
            if m:
                return m.group(1)
        except OSError:
            pass
        time.sleep(0.02)
    return None


def start(exe, sim_dir, http_port=0, rt=True, record=False, app=None):
    """Sim + preview server; writes sim_dir/run.json. Returns (sim, server, info).
    record (needs rt): inputs get a live "at" and POST /trace answers (Recorder)."""
    rec = Recorder() if record and rt else None   # before the launch: its clock bounds sim time
    sim = Sim(exe, sim_dir, ["--rt"] if rt else []).start()   # --rt overrides simlib's --no-rt
    try:
        srv = ThreadingHTTPServer(("127.0.0.1", http_port), Handler)
    except OSError:
        sim.stop()
        raise
    srv.daemon_threads = True
    srv.sim, srv.rec, srv.exe, srv.app = sim, rec, exe, app or app_of(exe)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    info = {"pid": sim.proc.pid, "pty": find_pty(sim.sim_dir),
            "sock": os.path.join(sim.sim_dir, "bridge.sock"),
            "http": "http://127.0.0.1:%d/" % srv.server_address[1]}
    with open(os.path.join(sim.sim_dir, "run.json"), "w") as f:
        json.dump(info, f)
    return sim, srv, info


def web(http_port=0):
    """The same server without a sim (`sprl web`: the device page). 127.0.0.1 only; the
    caller runs serve_forever(). Never opens a browser."""
    srv = ThreadingHTTPServer(("127.0.0.1", http_port), Handler)
    srv.daemon_threads = True
    srv.sim = None
    return srv


def stop(sim, srv):
    srv.shutdown()
    srv.server_close()
    sim.stop()
    try:
        os.unlink(os.path.join(sim.sim_dir, "run.json"))
    except OSError:
        pass


def live_info(sim_dir):
    """sim_dir/run.json, only if its pid is alive and is the sim of this sim dir (its command
    line has --sprl-dir=<sim_dir>); else None. A stale pty or port may belong to another
    program by now."""
    try:
        with open(os.path.join(sim_dir, "run.json")) as f:
            info = json.load(f)
        with open("/proc/%d/cmdline" % int(info["pid"]), "rb") as f:
            argv = f.read().split(b"\0")
    except (OSError, ValueError, KeyError, TypeError):
        return None
    want = ("--sprl-dir=" + os.path.abspath(sim_dir)).encode()
    return info if want in argv else None


def live_pty(sim_dir):
    """The uart pty of the live sim in sim_dir, else None."""
    return (live_info(sim_dir) or {}).get("pty")


def find_live(sim_dir=None, build=os.path.join(os.path.dirname(os.path.dirname(HERE)), "build")):
    """run.json of the running sim: sim_dir, else $SPRL_SIM_DIR, else the one live
    <build>/*-sim/sprl-sim (`sprl run`'s default). ValueError if none or more than one."""
    sim_dir = sim_dir or os.environ.get("SPRL_SIM_DIR")
    dirs = [sim_dir] if sim_dir else sorted(glob.glob(os.path.join(build, "*-sim", "sprl-sim")))
    live = [i for i in map(live_info, dirs) if i and i.get("http")]
    if len(live) != 1:
        raise ValueError("no running sim (start one with `sprl run`)" if not live else
                         "more than one running sim; pass --sim-dir or set SPRL_SIM_DIR")
    return live[0]


def post_input(url, line, timeout=5):
    """POST one §7 input line to a preview server's /input (127.0.0.1 only)."""
    if input_error(line):
        raise ValueError("bad input %s: %s" % (json.dumps(line), input_error(line)))
    u = urllib.parse.urlsplit(url)
    if u.hostname != "127.0.0.1":
        raise ValueError("%s: not a local sim" % url)
    c = http.client.HTTPConnection("127.0.0.1", u.port, timeout=timeout)
    try:
        c.request("POST", "/input", json.dumps(line), {"Content-Type": "application/json"})
        r = c.getresponse()
        body = r.read()
    finally:
        c.close()
    if r.status != 204:
        raise ValueError("sim refused the input (%d): %s" % (r.status, body.decode(errors="replace")))


def serve(exe, sim_dir, http_port, headless=False, rt=True, record=None, app=None):
    """record: write the live trace (boot to stop) there when the sim stops."""
    quit = []   # SIGTERM/SIGHUP: a flag, so one that lands during start() still cleans up
    for s in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(s, lambda *_: quit.append(1))
    if record and not rt:
        raise ValueError("--record needs real-time pacing (drop --no-rt)")
    sim, srv, info = start(exe, sim_dir, http_port, rt, record=rt, app=app)
    print("preview: %s  (a model, not hardware; open it yourself)" % info["http"], file=sys.stderr)
    print("run info: %s" % os.path.join(sim.sim_dir, "run.json"), file=sys.stderr)
    i = 0
    try:
        while sim.proc.poll() is None and not quit:
            if headless:
                new = sim.events[i:]
                i += len(new)
                for e in new:
                    print(json.dumps(e), flush=True)
            time.sleep(0.05)
        rc = 0 if quit else sim.exit_code()
    except KeyboardInterrupt:
        rc = 0
    finally:
        try:
            if record:
                lines = live_trace(srv)
                with open(record, "w") as f:
                    f.writelines(json.dumps(l) + "\n" for l in lines)
                print("wrote %s: %d inputs, %d ms (replay: sprl test run %s)"
                      % (record, sum("in" in l for l in lines), lines[0]["ms"], record), file=sys.stderr)
        finally:
            stop(sim, srv)
    print("sim exited %d (see %s/sim.log)" % (rc, sim.sim_dir), file=sys.stderr)
    return rc


# ---- traces ------------------------------------------------------------------------------------
def frames(events):
    """Bridge lines -> trace lines: LED changes grouped by t ({"t","led":{name: duty}}), exits."""
    out = []
    for e in events:
        if "led" in e:
            duty = round(e["pulse"] / e["period"], 4) if e["period"] else 0.0
            if out and out[-1]["t"] == e["t"] and "led" in out[-1]:
                out[-1]["led"][e["led"]] = duty
            else:
                out.append({"t": e["t"], "led": {e["led"]: duty}})
        elif "exit" in e:
            out.append({"t": e["t"], "exit": e["exit"]})
    return out


def play(exe, inputs, ms, sim_dir=None):
    """Run exe --no-rt until sim time ms (or its exit) with inputs [{"t","in"}] sent with "at".
    Returns (exit code, bridge lines)."""
    if len(inputs) > MAX_INPUTS:
        raise ValueError("%d inputs; the bridge holds at most %d waiting lines" % (len(inputs), MAX_INPUTS))
    own = sim_dir is None
    sim_dir = sim_dir or tempfile.mkdtemp(prefix="sprl-trace-")   # short path: socket limit
    sim = Sim(exe, sim_dir, ["--stop_at=%g" % (ms / 1000.0)])
    try:
        sim.start([dict(i["in"], at=i["t"]) for i in inputs])
        rc = sim.exit_code()
        sim.wait(lambda e: False, float("inf"))   # returns once the bridge has closed
        return rc, list(sim.events)
    finally:
        sim.stop()
        if own:
            shutil.rmtree(sim_dir, True)


def exe_crc(exe):
    with open(exe, "rb") as f:
        return "%08x" % zlib.crc32(f.read())


def record(exe, inputs, ms, app, sim_dir=None):
    """Trace lines (header first) for exe driven by inputs."""
    for i in inputs:
        err = input_error(dict(i["in"], at=i["t"]))
        if err:
            raise ValueError("input %s: %s" % (json.dumps(i), err))
    rc, events = play(exe, inputs, ms, sim_dir)
    errs = [e for e in events if "err" in e]
    if errs:
        raise ValueError("bridge refused inputs: %s" % json.dumps(errs))
    head = {"sprltrace": 1, "app": app, "tag_crc32": exe_crc(exe), "proto": 1, "ms": ms}
    body = sorted(inputs + frames(events), key=lambda l: (l["t"], "in" not in l))
    return [head] + body


def app_of(exe):
    """App name from build/<app>-sim/zephyr/zephyr.exe (`sprl run`'s layout)."""
    name = os.path.basename(os.path.dirname(os.path.dirname(os.path.abspath(exe))))
    return name[:-4] if name.endswith("-sim") else name


LIVE_LEAD_MS = 50   # a live input is applied this long after the latest sim time it can find


def _cut(ms):
    """Largest n < ms with n % 10 == 5: between two kernel ticks, so no bridge line sits on it."""
    return (ms - 6) // 10 * 10 + 5


class Recorder:
    """A live (real-time) session -> a trace that `replay` passes. Each input gets "at" = the
    host ms since just before the launch + LIVE_LEAD_MS. Real-time sim time never runs ahead
    of the host clock, so the input is still waiting when that time comes and the sim applies
    it at exactly "at", live and in the replay alike. The trace starts at boot; it ends at
    stop(), or just before the input that would be number MAX_INPUTS + 1 (the replay sends
    every input at boot)."""

    def __init__(self, clock=time.monotonic):
        self.clock, self.t0 = clock, clock()
        self.inputs, self.end = [], None

    def now(self):
        return math.ceil((self.clock() - self.t0) * 1000)   # up: an upper bound of sim time

    def stamp(self, o):
        """o with its "at"; recorded until the trace has ended."""
        o = dict(o, at=max(o.get("at", 0), self.now() + LIVE_LEAD_MS))
        if self.end is None:
            if len(self.inputs) < MAX_INPUTS:
                self.inputs.append({"t": o["at"], "in": {k: v for k, v in o.items() if k != "at"}})
            else:
                self.end = _cut(o["at"])
        return o

    def stop(self):
        """Ends the recording (idempotent); returns its length in sim ms."""
        if self.end is None:
            self.end = _cut(self.now() + 1)
        return self.end

    def trace(self, events, app, crc):
        ms = self.stop()
        body = [i for i in self.inputs if i["t"] < ms] + [l for l in frames(events) if l["t"] < ms]
        head = {"sprltrace": 1, "app": app, "tag_crc32": crc, "proto": 1, "ms": ms}
        return [head] + sorted(body, key=lambda l: (l["t"], "in" not in l))


def live_trace(srv):
    """Stop srv's recording and return its trace lines."""
    srv.rec.stop()
    time.sleep(0.2)   # ponytail: lines up to the cut are at most a poll away; a fixed wait, not a handshake
    return srv.rec.trace(list(srv.sim.events), srv.app, exe_crc(srv.exe))


def _series(lines):
    s = {}
    for l in lines:
        for k, d in l.get("led", {}).items():
            s.setdefault(k, []).append((l["t"], d))
        if "exit" in l:
            s.setdefault("exit", []).append((l["t"], l["exit"]))
    return s


def compare(want, got, dt=TICK_MS, dd=DUTY_TOL):
    """None if every LED/exit series matches (|dt| <= 1 tick, |dduty| <= 0.02, exit code
    exact), else a readable description of the earliest mismatch."""
    w, g = _series(want), _series(got)
    worst = None
    for k in sorted(set(w) | set(g)):
        a, b = w.get(k, []), g.get(k, [])
        for n in range(max(len(a), len(b))):
            x = a[n] if n < len(a) else None
            y = b[n] if n < len(b) else None
            tol = 0 if k == "exit" else dd
            if x and y and abs(x[0] - y[0]) <= dt and abs(x[1] - y[1]) <= tol:
                continue
            t = min(v[0] for v in (x, y) if v)
            if worst is None or t < worst[0]:
                fmt = lambda v: "nothing" if v is None else "t=%d %s=%s" % (v[0], "code" if k == "exit" else "duty", v[1])
                worst = (t, "%s change #%d: expected %s, got %s (%d expected, %d got; tolerance "
                         "%d ms, duty %.2f)" % (k, n + 1, fmt(x), fmt(y), len(a), len(b), dt, dd))
            break
    return worst and worst[1]


def load(path):
    with open(path) as f:
        lines = [json.loads(l) for l in f if l.strip()]
    if not lines or lines[0].get("sprltrace") != 1 or lines[0].get("proto") != 1:
        raise ValueError("%s: not a sprltrace v1 / proto 1 file" % path)
    return lines[0], lines[1:]


def replay(path, exe, sim_dir=None, out=sys.stdout):
    """0 = trace matches, 1 = mismatch (first differing frame printed)."""
    head, body = load(path)
    if head.get("tag_crc32") != exe_crc(exe):
        print("note: %s was recorded against another build of %s" % (path, head.get("app")), file=out)
    inputs = [l for l in body if "in" in l]
    _, events = play(exe, inputs, head["ms"], sim_dir)
    errs = [e for e in events if "err" in e]
    diff = "bridge refused inputs: %s" % json.dumps(errs) if errs else compare(body, frames(events))
    if diff:
        print("FAIL %s: %s" % (path, diff), file=out)
        return 1
    print("PASS %s: %d frames, %d inputs" % (path, sum("in" not in l for l in body), len(inputs)), file=out)
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("serve", help="run the sim with the preview server")
    s.add_argument("exe")
    s.add_argument("--sim-dir", default=os.environ.get("SPRL_SIM_DIR") or "sprl-sim")
    s.add_argument("--http-port", type=int, default=8765)
    s.add_argument("--headless", action="store_true", help="also print bridge lines to stdout")
    s.add_argument("--no-rt", action="store_true", help="sim time as fast as possible")
    s.add_argument("--record", metavar="T.sprltrace", help="write the live session (boot to stop) as a trace")
    s.add_argument("--app", help="app name for the trace header (default: from the exe's build dir)")
    r = sub.add_parser("record", help="record a trace")
    r.add_argument("exe")
    r.add_argument("-o", "--output", required=True)
    r.add_argument("--inputs", help="JSON lines of §7 inputs, each with \"at\" (sim ms)")
    r.add_argument("--ms", type=int, default=3000, help="sim time to record (default 3000)")
    r.add_argument("--app", help="app name for the header (default: the exe's build dir)")
    p = sub.add_parser("replay", help="replay traces; exit 1 on mismatch")
    p.add_argument("trace", nargs="+")
    p.add_argument("--exe", required=True)
    k = sub.add_parser("press", help="press (or --up: release) a key on the running sim")
    k.add_argument("key", choices=KEYS)
    k.add_argument("--up", action="store_true", help="release instead of press")
    f = sub.add_parser("fader", help="move a fader on the running sim")
    f.add_argument("fader", type=int, choices=(1, 2, 3, 4), help="fader 1-4")
    f.add_argument("value", type=float, help="position 0 (bottom) to 1 (top)")
    for x in (k, f):
        x.add_argument("--sim-dir", help="sim dir with run.json (default: $SPRL_SIM_DIR, else the one "
                                         "running build/*-sim/sprl-sim)")
    a = ap.parse_args(argv)
    try:
        if a.cmd in ("press", "fader"):
            line = {"key": a.key, "down": not a.up} if a.cmd == "press" else {"fader": a.fader, "v": a.value}
            post_input(find_live(a.sim_dir)["http"], line)
            print("sent %s" % json.dumps(line))
            return 0
        if a.cmd == "serve":
            return serve(a.exe, a.sim_dir, a.http_port, a.headless, not a.no_rt, a.record, a.app)
        if a.cmd == "record":
            inputs = []
            if a.inputs:
                with open(a.inputs) as f:
                    for l in f:
                        if l.strip():
                            o = json.loads(l)
                            inputs.append({"t": o.pop("at"), "in": o})
            app = a.app or os.path.basename(os.path.dirname(os.path.dirname(os.path.abspath(a.exe))))
            lines = record(a.exe, inputs, a.ms, app)
            with open(a.output, "w") as f:
                f.writelines(json.dumps(l) + "\n" for l in lines)
            print("wrote %s: %d lines" % (a.output, len(lines)))
            return 0
        return max(replay(t, a.exe) for t in a.trace)
    except (OSError, ValueError, KeyError, RuntimeError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
