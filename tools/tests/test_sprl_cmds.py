# SPDX-License-Identifier: Apache-2.0
"""sprl commands (scripts/sprl_cmds), preview server and traces (tools/sprl_sim.py).

Sim tests need the template built for the sim (tests/sim/run.sh does it):
  SPRL_SIM_BUILD=<prefix>  -> <prefix>-template/zephyr/zephyr.exe (default <ws>/build/sim)
They are skipped when it is missing. SPRL_TEST_TMP sets where sim dirs go (default: system
temp). Headless: no browser; HTTP on 127.0.0.1 only; the install tests use fakes only.
"""
import http.client
import io
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stdout
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
REPO = os.path.dirname(TOOLS)
WS = os.path.dirname(REPO)
sys.path.insert(0, TOOLS)
sys.path.insert(0, os.path.join(REPO, "scripts", "sprl_cmds"))
import sprl_install as si  # noqa: E402
import sprl_pack  # noqa: E402
import sprl_sim  # noqa: E402

try:
    import commands  # scripts/sprl_cmds/commands.py; needs the workspace tool's package
except ImportError:
    commands = None

EXE = os.environ.get("SPRL_SIM_BUILD", os.path.join(WS, "build", "sim")) + "-template/zephyr/zephyr.exe"
TRACE = os.path.join(REPO, "tests", "sim", "traces", "template.sprltrace")
need_sim = unittest.skipUnless(os.path.exists(EXE), "no %s (run tests/sim/run.sh)" % EXE)
need_cmds = unittest.skipUnless(commands, "west not importable")


def tmpdir(t):
    base = os.environ.get("SPRL_TEST_TMP")
    if base:
        os.makedirs(base, exist_ok=True)
    d = tempfile.mkdtemp(prefix="sprl-", dir=base)   # short: the socket path limit is 100 B
    t.addCleanup(shutil.rmtree, d, True)
    return d


class Pure(unittest.TestCase):
    def test_input_validation(self):
        ok = [{"key": "track_1", "down": True}, {"fader": 4, "v": 0.5, "at": 10}, {"batt_mv": 3300}, {}]
        bad = [[], {"key": "track_5", "down": True}, {"key": "fn", "down": 1}, {"fader": 0, "v": 0.5},
               {"fader": 1, "v": 1.5}, {"batt_mv": -1}, {"at": -1}, {"at": True}, {"exit": 10},
               {"key": "fn", "down": True, "x": 1}]
        for o in ok:
            self.assertIsNone(sprl_sim.input_error(o), o)
        for o in bad:
            self.assertIsNotNone(sprl_sim.input_error(o), o)

    def test_compare_tolerances(self):
        want = [{"t": 100, "led": {"play_1": 0.125}}, {"t": 200, "led": {"play_1": 0.0}}, {"t": 300, "exit": 10}]
        same = [{"t": 110, "led": {"play_1": 0.14}}, {"t": 190, "led": {"play_1": 0.0}}, {"t": 305, "exit": 10}]
        self.assertIsNone(sprl_sim.compare(want, same))
        for got in ([{"t": 111, "led": {"play_1": 0.125}}] + want[1:],     # 11 ms late
                    [{"t": 100, "led": {"play_1": 0.15}}] + want[1:],      # duty off by 0.025
                    want[:2] + [{"t": 300, "exit": 11}],                   # wrong exit code
                    want[:2],                                              # missing exit
                    want + [{"t": 400, "led": {"play_2": 1.0}}]):          # extra LED
            self.assertIsNotNone(sprl_sim.compare(want, got), got)
        self.assertIn("play_1 change #1", sprl_sim.compare(want, [{"t": 150, "led": {"play_1": 0.125}}] + want[1:]))


@need_cmds
class New(unittest.TestCase):
    def test_new_copies_and_renames_template(self):
        d = tmpdir(self)
        with redirect_stdout(io.StringIO()):
            self.assertEqual(commands.new_app("my_app", d), 0)
            self.assertEqual(commands.new_app("my_app", d, err=lambda s: None), 2)   # exists
            self.assertEqual(commands.new_app("My-App", d, err=lambda s: None), 2)   # bad name
        app = os.path.join(d, "my_app")
        tpl = os.path.join(REPO, "apps", "template")
        self.assertEqual(sorted(os.listdir(app)), sorted(os.listdir(tpl)))
        with open(os.path.join(app, "CMakeLists.txt")) as f:
            self.assertIn("project(my_app)", f.read())
        with open(os.path.join(app, "src", "main.c")) as f, open(os.path.join(tpl, "src", "main.c")) as g:
            self.assertEqual(f.read(), g.read())


@need_cmds
class TraceApp(unittest.TestCase):
    def test_trace_app_must_be_a_plain_name(self):
        self.assertEqual(commands.trace_exe("W", "template"),
                         os.path.join("W", "build", "template-sim", "zephyr", "zephyr.exe"))
        for bad in ("../../x", "a/b", "..", "/abs", "", None, 3, "Template", "x" * 32, "a\\b"):
            with self.assertRaises(ValueError, msg=repr(bad)):
                commands.trace_exe("W", bad)


@need_cmds
class Install(unittest.TestCase):
    def setUp(self):
        bins = [os.path.join(WS, "build", a, "zephyr", "zephyr.bin") for a in ("template", "midi")]
        bins = [b for b in bins if os.path.exists(b)]
        if not bins:
            self.skipTest("no build/template or build/midi zephyr.bin")
        self.sprl = os.path.join(tmpdir(self), "app.sprl")
        with open(bins[0], "rb") as f, open(self.sprl, "wb") as o:
            o.write(sprl_pack.pack(f.read(), "app", "1.0", 0x11, sprl_pack.link_addr(bins[0])))

    def test_dry_run_touches_no_device(self):
        boom = mock.Mock(side_effect=AssertionError("device opened"))
        out = []
        with mock.patch.object(si, "open_serial", boom), mock.patch.object(si, "open_sim", boom):
            self.assertEqual(commands.install(self.sprl, 3, yes=False, out=out.append), 0)
        boom.assert_not_called()
        self.assertIn("dry run", out[0])
        self.assertIn("slot 3", out[0])

    def test_bad_file_refused_before_device(self):
        bad = self.sprl + ".bad"
        with open(self.sprl, "rb") as f, open(bad, "wb") as o:
            o.write(f.read()[:-1])
        boom = mock.Mock(side_effect=AssertionError("device opened"))
        with mock.patch.object(si, "open_serial", boom):
            self.assertEqual(commands.install(bad, 3, yes=True, out=lambda s: None), 1)
        boom.assert_not_called()

    @unittest.skipUnless(shutil.which("cc"), "needs cc for the installer's host core")
    def test_yes_installs_on_fake_device(self):
        """--yes: the real push path, with the serial port swapped for the installer's C core
        on a fake eMMC."""
        state = os.path.join(tmpdir(self), "card.img")
        ports = []
        fake = lambda port=None, from_app=False: (ports.append(port), si.open_sim(state))[1]
        with mock.patch.object(si, "open_serial", fake), redirect_stdout(io.StringIO()), \
                mock.patch("sys.stderr", io.StringIO()):
            # untested image (not in verified.json): refused until --yes-untested
            self.assertEqual(commands.install(self.sprl, 3, yes=True, port="fake0", out=lambda s: None), 1)
            self.assertEqual(ports, [])
            self.assertEqual(commands.install(self.sprl, 3, yes=True, port="fake0", out=lambda s: None,
                                              untested=True), 0)
            out = io.StringIO()
            with redirect_stdout(out):
                self.assertEqual(si.main(["--dry-run", "--sim-state", state, "ls"]), 0)
        self.assertEqual(ports, ["fake0"])
        self.assertRegex(out.getvalue(), r"\n 3  app  1\.0 ")


@need_sim
class Serve(unittest.TestCase):
    """`sprl run --headless` core: sim + preview server as a child process."""

    def setUp(self):
        self.dir = tmpdir(self)
        self.p = subprocess.Popen([sys.executable, os.path.join(TOOLS, "sprl_sim.py"), "serve", EXE,
                                   "--sim-dir", self.dir, "--http-port", "0", "--headless"],
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        self.addCleanup(self.cleanup)
        run = os.path.join(self.dir, "run.json")
        end = time.monotonic() + 20
        while not os.path.exists(run) or not os.path.getsize(run):
            self.assertIsNone(self.p.poll(), "server exited")
            self.assertLess(time.monotonic(), end, "no run.json")
            time.sleep(0.05)
        time.sleep(0.05)
        with open(run) as f:
            self.info = json.load(f)
        self.port = int(self.info["http"].rsplit(":", 1)[1].strip("/"))

    def cleanup(self):
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGINT)   # serve() stops the sim and removes run.json
            try:
                self.p.wait(10)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
        self.p.stdout.close()
        try:   # belt and braces: never leave a sim running
            os.kill(self.info["pid"], signal.SIGKILL)
        except (OSError, AttributeError, KeyError):
            pass

    def req(self, method, path, body=None, headers=None):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        self.addCleanup(c.close)
        c.request(method, path, body, headers or {})
        return c.getresponse()

    def post(self, obj, **headers):
        h = {"Content-Type": "application/json"}
        h.update(headers)
        return self.req("POST", "/input", json.dumps(obj), h)

    def events(self, pred, n=400):
        r = self.req("GET", "/events")
        self.assertEqual(r.status, 200)
        self.assertEqual(r.getheader("Content-Type"), "text/event-stream")
        for _ in range(n):
            line = r.fp.readline().decode()
            if line.startswith("data: "):
                e = json.loads(line[6:])
                if pred(e):
                    return e
        self.fail("no matching event")

    def test_run_json_page_events_input(self):
        self.assertEqual(set(self.info), {"pid", "pty", "sock", "http"})
        self.assertTrue(self.info["http"].startswith("http://127.0.0.1:"))
        self.assertTrue(self.info["pty"].startswith("/dev/"))
        self.assertEqual(self.info["sock"], os.path.join(os.path.abspath(self.dir), "bridge.sock"))
        os.kill(self.info["pid"], 0)   # the sim is alive

        page = self.req("GET", "/").read().decode()
        self.assertIn("A model, not hardware", page)
        self.assertEqual(self.req("GET", "/preview/preview.js").status, 200)

        # the status patterns (loading, bar, ready) come first, then the heartbeat on Play 1
        self.assertEqual(self.events(lambda e: e.get("led") == "play_1")["led"], "play_1")
        self.assertEqual(self.post({"key": "track_2", "down": True}).status, 204)
        self.assertEqual(self.events(lambda e: e.get("input") == 3)["v"], 1)   # INPUT_KEY_2
        self.assertEqual(self.post({"key": "track_2", "down": False}).status, 204)
        self.assertEqual(self.events(lambda e: e.get("input") == 3 and e["v"] == 0)["v"], 0)

        line = self.p.stdout.readline()   # --headless echoes bridge lines
        self.assertIn("hello", json.loads(line))

        self.assert_stops(signal.SIGINT)   # Ctrl-C

    def assert_stops(self, sig):
        """sig stops the server: sim gone, run.json removed."""
        self.p.send_signal(sig)
        self.assertEqual(self.p.wait(10), 0)
        self.assertFalse(os.path.exists(os.path.join(self.dir, "run.json")))
        with self.assertRaises(ProcessLookupError):
            os.kill(self.info["pid"], 0)   # serve() reaped it, so the pid is gone, not a zombie

    @need_cmds
    def test_sigterm_and_log_pty(self):
        env = {"SPRL_SIM_DIR": self.dir}
        self.assertEqual(commands.debug_argv("log", [], env), ["--pty", self.info["pty"]])
        self.assertEqual(commands.debug_argv("log", ["--port", "X"], env), ["--port", "X"])
        self.assertEqual(commands.debug_argv("stats", [], env), [])
        cwd = os.getcwd()   # no SPRL_SIM_DIR: ./run.json is never used
        os.chdir(self.dir)
        try:
            self.assertEqual(commands.debug_argv("log", [], {}), [])
        finally:
            os.chdir(cwd)
        self.assert_stops(signal.SIGTERM)
        self.assertEqual(commands.debug_argv("log", [], env), [])

    @need_cmds
    def test_sighup_and_stale_run_json(self):
        self.assert_stops(signal.SIGHUP)
        stale = dict(self.info, pid=os.getpid())   # alive, but not this sim dir's sim
        for info in (self.info, stale):   # dead pid / foreign pid
            with open(os.path.join(self.dir, "run.json"), "w") as f:
                json.dump(info, f)
            self.assertIsNone(sprl_sim.live_pty(self.dir), info)
            self.assertEqual(commands.debug_argv("log", [], {"SPRL_SIM_DIR": self.dir}), [])

    def raw(self, head, body=b""):
        with socket.create_connection(("127.0.0.1", self.port), timeout=10) as s:
            s.sendall(head.replace("\n", "\r\n").encode() % self.port + b"\r\n" + body)
            return int(s.makefile("rb").readline().split()[1])

    def test_bad_requests_and_allowlist(self):
        post = "POST /input HTTP/1.1\nHost: 127.0.0.1:%d\nContent-Type: application/json\n"
        body = b'{"key":"fn","down":false}'
        self.assertEqual(self.raw(post + "Content-Length: abc\n", body), 400)
        self.assertEqual(self.raw(post, body), 400)   # missing
        self.assertEqual(self.raw(post + "Content-Length: -5\n", body), 413)
        self.assertEqual(self.raw(post + "Content-Length: 100000\n", body), 413)   # never read
        self.assertEqual(self.raw(post + "Content-Length: 25\n", body), 204)
        self.assertEqual(self.p.poll(), None)   # no traceback killed it
        for path in ("/test/run.mjs", "/app.js", "/index.html.bak", "/preview/", "/preview",
                     "/", "/preview/../app.js", "/%2e%2e/README.md", "/editors/", "/preview/../sprl.js"):
            r = self.req("GET", path)
            r.read()
            ok = ("/", "/preview/", "/editors/", "/preview/../sprl.js")   # dir -> index.html; sprl.js is SERVED_FILES
            self.assertEqual(r.status, 200 if path in ok else 404, path)

    def test_refusals(self):
        self.assertEqual(self.post({"key": "fn", "down": True}, Origin="http://evil.example").status, 403)
        self.assertEqual(self.post({"key": "fn", "down": True}, Host="evil.example:%d" % self.port).status, 403)
        self.assertEqual(self.req("GET", "/", headers={"Host": "evil.example"}).status, 403)
        self.assertEqual(self.req("GET", "/events", headers={"Origin": "http://evil.example"}).status, 403)
        self.assertEqual(self.post({"key": "nope", "down": True}).status, 400)
        self.assertEqual(self.req("POST", "/input", '{"key":"fn","down":true}', {"Content-Type": "text/plain"}).status, 415)
        ok = self.post({"key": "track_3", "down": True}, Origin="http://127.0.0.1:%d" % self.port)
        self.assertEqual(ok.status, 204)
        # nothing refused reached the sim: the bridge applies in order, so a forwarded fn press
        # (INPUT_KEY_MENU 139) would show before the allowed Track 3 press (INPUT_KEY_3 = 4)
        seen = []
        self.events(lambda e: seen.append(e) or e.get("input") == 4)
        self.assertFalse([e for e in seen if e.get("input") == 139 or "err" in e], seen)


@need_sim
class Traces(unittest.TestCase):
    def test_template_trace_passes(self):
        out = io.StringIO()
        self.assertEqual(sprl_sim.replay(TRACE, EXE, tmpdir(self), out), 0, out.getvalue())

    def test_record_replay_round_trip(self):
        d = tmpdir(self)
        inputs = [{"t": 300, "in": {"fader": 1, "v": 1}}, {"t": 500, "in": {"key": "play", "down": True}},
                  {"t": 700, "in": {"key": "play", "down": False}}]
        lines = sprl_sim.record(EXE, inputs, 2500, "template", os.path.join(d, "s"))
        self.assertEqual(lines[0]["sprltrace"], 1)
        self.assertGreaterEqual(sum("led" in l for l in lines), 4)
        path = os.path.join(d, "t.sprltrace")
        with open(path, "w") as f:
            f.writelines(json.dumps(l) + "\n" for l in lines)
        out = io.StringIO()
        self.assertEqual(sprl_sim.replay(path, EXE, os.path.join(d, "s"), out), 0, out.getvalue())

    def test_wrong_trace_fails(self):
        d = tmpdir(self)
        head, body = sprl_sim.load(TRACE)
        for i, l in enumerate(body):
            if "play_1" in l.get("led", {}) and i > 3:
                body[i] = dict(l, t=l["t"] + 50)   # one frame 50 ms late
                break
        path = os.path.join(d, "bad.sprltrace")
        with open(path, "w") as f:
            f.writelines(json.dumps(l) + "\n" for l in [head] + body)
        out = io.StringIO()
        self.assertEqual(sprl_sim.replay(path, EXE, os.path.join(d, "s"), out), 1)
        self.assertRegex(out.getvalue(), r"FAIL .*play_1 change #\d+: expected t=\d+ duty=[\d.]+, got t=\d+")


@need_cmds
@need_cmds
class Studio(unittest.TestCase):
    """`sprl studio`: npx electron tools/desktop; install hint without node_modules. Nothing is launched."""

    def test_install_hint_then_npx(self):
        d = tmpdir(self)
        calls, out = [], []
        run = lambda argv, cwd: calls.append((argv, cwd)) or 0  # noqa: E731
        self.assertEqual(commands.studio(d, run, out.append), 1)
        self.assertEqual(calls, [])
        self.assertIn("npm install", out[0])
        os.makedirs(os.path.join(d, "node_modules", "electron"))
        self.assertEqual(commands.studio(d, run, out.append), 0)
        self.assertEqual(calls, [(["npx", "--no-install", "electron", d], d)])
        self.assertEqual(commands.DESKTOP, os.path.join(REPO, "tools", "desktop"))

    def test_page(self):
        d = tmpdir(self)
        os.makedirs(os.path.join(d, "node_modules", "electron"))
        calls = []
        run = lambda argv, cwd: calls.append(argv) or 0  # noqa: E731
        self.assertEqual(commands.studio(d, run, page="flash"), 0)
        self.assertEqual(calls, [["npx", "--no-install", "electron", d, "--page=flash"]])

    def test_potato(self):
        d = tmpdir(self)
        os.makedirs(os.path.join(d, "node_modules", "electron"))
        calls = []
        run = lambda argv, cwd: calls.append(argv) or 0  # noqa: E731
        self.assertEqual(commands.studio(d, run, page="preview", potato="on"), 0)
        self.assertEqual(calls, [["npx", "--no-install", "electron", d, "--page=preview", "--potato=on"]])


class SimInput(unittest.TestCase):
    """`sprl sim press|fader`: POST /input to the sim found by run.json. A fake sim behind the
    real preview handler; a sleeping child stands in for the sim's pid."""

    def setUp(self):
        self.sent = []
        srv = sprl_sim.web(0)
        srv.sim = mock.Mock(send=self.sent.append)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(lambda: (srv.shutdown(), srv.server_close()))
        self.dir = tmpdir(self)
        self.write_run(self.dir, srv.server_address[1])

    def write_run(self, d, port):
        p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)", "--sprl-dir=" + os.path.abspath(d)])
        self.addCleanup(lambda: (p.kill(), p.wait()))
        with open(os.path.join(d, "run.json"), "w") as f:
            json.dump({"pid": p.pid, "pty": None, "http": "http://127.0.0.1:%d/" % port}, f)

    def main(self, *argv):
        err = io.StringIO()
        with redirect_stdout(io.StringIO()), mock.patch("sys.stderr", err):
            rc = sprl_sim.main(list(argv))
        return rc, err.getvalue()

    def test_press_and_fader(self):
        self.assertEqual(self.main("press", "play", "--sim-dir", self.dir)[0], 0)
        self.assertEqual(self.main("press", "fn", "--up", "--sim-dir", self.dir)[0], 0)
        with mock.patch.dict(os.environ, {"SPRL_SIM_DIR": self.dir}):
            self.assertEqual(self.main("fader", "2", "0.25")[0], 0)
        self.assertEqual(self.sent, [{"key": "play", "down": True}, {"key": "fn", "down": False}, {"fader": 2, "v": 0.25}])

    def test_refusals(self):
        with self.assertRaises(SystemExit), mock.patch("sys.stderr", io.StringIO()):
            sprl_sim.main(["fader", "5", "0.5", "--sim-dir", self.dir])
        rc, err = self.main("fader", "1", "1.5", "--sim-dir", self.dir)
        self.assertEqual(rc, 2)
        self.assertIn("fader 1..4, v 0..1", err)
        rc, err = self.main("press", "play", "--sim-dir", tmpdir(self))   # no run.json
        self.assertEqual(rc, 2)
        self.assertIn("no running sim", err)
        self.assertEqual(self.sent, [])

    def test_find_live_in_build(self):
        build = tmpdir(self)
        for app in ("a", "b"):
            os.makedirs(os.path.join(build, app + "-sim", "sprl-sim"))
        with mock.patch.dict(os.environ, {"SPRL_SIM_DIR": ""}):
            with self.assertRaisesRegex(ValueError, "no running sim"):
                sprl_sim.find_live(build=build)
            self.write_run(os.path.join(build, "a-sim", "sprl-sim"), 1)
            self.assertEqual(sprl_sim.find_live(build=build)["http"], "http://127.0.0.1:1/")
            self.write_run(os.path.join(build, "b-sim", "sprl-sim"), 2)
            with self.assertRaisesRegex(ValueError, "more than one"):
                sprl_sim.find_live(build=build)


@need_cmds
class Export(unittest.TestCase):
    def test_runs_export_mjs(self):
        calls = []
        self.assertEqual(commands.export("led", "d.json", run=lambda argv: calls.append(argv) or 0), 0)
        commands.export("input", None, run=lambda argv: calls.append(argv) or 0)
        mjs = os.path.join(TOOLS, "web", "editors", "export.mjs")
        self.assertEqual(calls, [["node", mjs, "led", "d.json"], ["node", mjs, "input", "/dev/stdin"]])

    @unittest.skipUnless(shutil.which("node"), "needs node")
    def test_real_node_reports_a_bad_file(self):
        bad = os.path.join(tmpdir(self), "bad.json")
        with open(bad, "w") as f:
            f.write("{")
        run = lambda argv: subprocess.run(argv, capture_output=True).returncode  # noqa: E731
        self.assertEqual(commands.export("manifest", bad, run=run), 1)


@need_cmds
class Flash(unittest.TestCase):
    """`sprl te-flash`: te_flash.py's own checks; a dry run unless the human types ERASE. The
    real path runs against te_flash.FakePort, never a serial port."""

    def setUp(self):
        import te_flash
        self.t = te_flash
        d = os.path.join(tmpdir(self), "zephyr")
        os.makedirs(d)
        self.bin = os.path.join(d, "zephyr.bin")
        with open(self.bin, "wb") as f:   # SP in RAM, Thumb reset vector inside a 0x20000 image
            f.write(struct.pack("<II", 0x20010000, 0x20009) + bytes(4088))
        with open(os.path.join(d, ".config"), "w") as f:
            f.write("CONFIG_FLASH_BASE_ADDRESS=0x0\nCONFIG_FLASH_LOAD_OFFSET=0x20000\n")
        self.fake = te_flash.FakePort()
        self.opened = []
        p1 = mock.patch.object(te_flash, "SerialPort", lambda dev: (self.opened.append(dev), self.fake)[1])
        p2 = mock.patch.object(te_flash, "find_port", lambda: "/dev/fake-bootloader")
        p3 = mock.patch.object(te_flash, "await_reboot", lambda comports: (True, "rebooted"))
        for p in (p1, p2, p3):
            p.start()
            self.addCleanup(p.stop)

    def flash(self, *a, **kw):
        out = []
        with redirect_stdout(io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
            rc = commands.flash(self.bin, *a, out=out.append, **kw)
        return rc, "\n".join(out)

    def test_dry_run_by_default(self):
        rc, out = self.flash()
        self.assertEqual(rc, 0)
        self.assertIn("STOCK TE FIRMWARE FOR GOOD", out)
        self.assertIn("sprl te-flash %s --confirm ERASE" % self.bin, out)
        self.assertEqual((self.opened, self.fake.writes), ([], []))
        # not "flash": that would shadow the workspace tool's built-in and warn on every sprl run
        self.assertEqual(commands.Flash.NAME, "te-flash")

    def test_word_gate(self):
        for word in ("", "erase", "ERASE ", "yes", "ERAS"):
            ask = mock.Mock(return_value=word)
            rc, out = self.flash(word or "", ask=ask)
            self.assertEqual(rc, 1, word)
            self.assertIn("not flashed", out)
        rc, out = self.flash("", ask=mock.Mock(side_effect=EOFError))
        self.assertEqual(rc, 1)
        self.assertEqual((self.opened, self.fake.writes), ([], []))

    def test_guards_run_before_the_word(self):
        with open(self.bin, "r+b") as f:
            f.write(struct.pack("<I", 0xFFFFFFFF))   # SP outside RAM
        rc, _ = self.flash("ERASE")
        self.assertEqual(rc, 1)
        self.assertEqual(self.opened, [])

    def test_erase_flashes(self):
        rc, out = self.flash("ERASE", port="/dev/x")
        self.assertEqual(rc, 0)
        self.assertEqual(self.opened, ["/dev/x"])
        cmds = [self.t.parse_response(w)[0] for w in self.fake.writes]
        self.assertEqual(cmds[:2], [0x52, 0x46])
        rc, _ = self.flash("", ask=mock.Mock(return_value="ERASE"))
        self.assertEqual(rc, 0)
        self.assertEqual(self.opened, ["/dev/x", "/dev/fake-bootloader"])


class Web(unittest.TestCase):
    """`sprl web`: tools/web on 127.0.0.1 without a sim; prints the URL, never opens a browser."""

    def test_serves_device_page_loopback_only_no_browser(self):
        code = ("import sys, webbrowser\n"
                "def no(*a, **k): sys.exit('browser opened')\n"
                "webbrowser.open = webbrowser.open_new = webbrowser.open_new_tab = no\n"
                "sys.path[:0] = [%r, %r]\nimport commands\nsys.exit(commands.web(0))\n"
                % (TOOLS, os.path.join(REPO, "scripts", "sprl_cmds")))
        p = subprocess.Popen([sys.executable, "-c", code], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.addCleanup(lambda: (p.poll() is None and p.terminate(), p.wait(10), p.stdout.close(), p.stderr.close()))
        line = p.stdout.readline()
        m = re.search(r"http://127\.0\.0\.1:(\d+)/device/", line)
        self.assertTrue(m, line + p.stderr.read() if p.poll() is not None else line)
        port = int(m.group(1))
        listen = [s for s in open("/proc/net/tcp").read().splitlines()[1:] if s.split()[1].endswith(":%04X" % port)]
        self.assertTrue(listen and all(s.split()[1].startswith("0100007F:") for s in listen), listen)
        for path, want in (("/device/", 200), ("/device/flash.mjs", 200), ("/device/spike.mjs", 200),
                           ("/device/page.mjs", 200), ("/events", 404), ("/sprl.js", 200), ("/device/panels.mjs", 200),
                           ("/app.js", 404), ("/test/run.mjs", 404)):
            c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            c.request("GET", path)
            r = c.getresponse()
            body = r.read()
            c.close()
            self.assertEqual(r.status, want, path)
            if path == "/device/":
                self.assertIn(b"page.mjs", body)
            if want == 200 and path.endswith(".mjs"):   # module scripts need a JS type
                self.assertIn("javascript", r.getheader("Content-Type"))
        self.assertIsNone(p.poll())   # still serving: no browser hook fired, no crash


if __name__ == "__main__":
    unittest.main()
