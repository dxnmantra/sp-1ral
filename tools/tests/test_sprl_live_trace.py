# SPDX-License-Identifier: Apache-2.0
"""Live trace recording (`sprl run --record`, the preview's stop & save trace): the Recorder,
POST /trace, and end to end: a scripted real-time session on build/sim-template is recorded,
then replays to PASS; a mutated trace and another app's build FAIL. Headless; no device."""
import http.client
import io
import json
import os
import subprocess
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_sprl_cmds import EXE, TOOLS, WS, need_sim, tmpdir  # noqa: E402
import sprl_sim  # noqa: E402

OTHER = os.environ.get("SPRL_SIM_BUILD", os.path.join(WS, "build", "sim")) + "-test/zephyr/zephyr.exe"


class Clock:
    def __init__(self):
        self.t = 100.0

    def __call__(self):
        return self.t


class RecorderPure(unittest.TestCase):
    def test_cut_is_between_ticks_and_below(self):
        for ms in range(6, 3000):
            c = sprl_sim._cut(ms)
            self.assertEqual(c % 10, 5)
            self.assertTrue(ms - 10 <= c < ms, ms)

    def test_stamp_record_stop(self):
        clk = Clock()
        r = sprl_sim.Recorder(clk)
        clk.t += 0.25
        self.assertEqual(r.stamp({"key": "play", "down": True}), {"key": "play", "down": True, "at": 300})
        clk.t += 0.25
        self.assertEqual(r.stamp({"fader": 2, "v": 0.5, "at": 9000})["at"], 9000)   # a later "at" is kept
        self.assertEqual(r.inputs, [{"t": 300, "in": {"key": "play", "down": True}},
                                    {"t": 9000, "in": {"fader": 2, "v": 0.5}}])
        clk.t += 0.5
        self.assertEqual(r.stop(), 995)   # host ms 1000 -> cut 995
        clk.t += 5
        self.assertEqual(r.stop(), 995)   # idempotent
        r.stamp({"key": "play", "down": False})
        self.assertEqual(len(r.inputs), 2)   # nothing after the end

    def test_cap_ends_before_the_extra_input(self):
        clk = Clock()
        r = sprl_sim.Recorder(clk)
        for _ in range(sprl_sim.MAX_INPUTS + 3):
            clk.t += 0.125
            r.stamp({"fader": 1, "v": 0})
        self.assertEqual(len(r.inputs), sprl_sim.MAX_INPUTS)
        last_ok, extra = r.inputs[-1]["t"], (sprl_sim.MAX_INPUTS + 1) * 125 + 50
        self.assertEqual(r.stop(), sprl_sim._cut(extra))
        self.assertTrue(last_ok < r.stop() < extra)

    def test_trace_sorted_and_cut(self):
        clk = Clock()
        r = sprl_sim.Recorder(clk)
        clk.t += 0.0625
        r.stamp({"key": "fn", "down": True})   # 62.5 -> t=113
        clk.t += 0.25
        events = [{"hello": "sprl-sim", "proto": 1}, {"t": 0, "led": "play_1", "pulse": 1, "period": 8},
                  {"t": 100, "led": "play_1", "pulse": 0, "period": 8}, {"t": 120, "wdt": 1},
                  {"t": 320, "led": "play_2", "pulse": 8, "period": 8}]   # after the cut (305)
        lines = r.trace(events, "template", "0000abcd")
        self.assertEqual(lines, [
            {"sprltrace": 1, "app": "template", "tag_crc32": "0000abcd", "proto": 1, "ms": 305},
            {"t": 0, "led": {"play_1": 0.125}},
            {"t": 100, "led": {"play_1": 0.0}},
            {"t": 113, "in": {"key": "fn", "down": True}}])

    def test_app_of(self):
        self.assertEqual(sprl_sim.app_of("/w/build/template-sim/zephyr/zephyr.exe"), "template")
        self.assertEqual(sprl_sim.app_of("/w/build/sim-template/zephyr/zephyr.exe"), "sim-template")

    def test_no_trace_without_a_sim(self):
        srv = sprl_sim.web(0)
        import threading
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        c = http.client.HTTPConnection("127.0.0.1", srv.server_address[1], timeout=5)
        c.request("POST", "/trace")
        self.assertEqual(c.getresponse().status, 404)
        c.close()


def post_trace(http_url, **headers):
    port = int(http_url.rsplit(":", 1)[1].strip("/"))
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        c.request("POST", "/trace", headers=headers)
        r = c.getresponse()
        return r, r.read()
    finally:
        c.close()


@need_sim
class LiveEndToEnd(unittest.TestCase):
    def replay(self, lines, exe=EXE):
        d = tmpdir(self)
        path = os.path.join(d, "t.sprltrace")
        with open(path, "w") as f:
            f.writelines(json.dumps(l) + "\n" for l in lines)
        out = io.StringIO()
        return sprl_sim.replay(path, exe, os.path.join(d, "s"), out), out.getvalue()

    def test_preview_post_trace(self):
        """The page's path: POST /trace ends the recording and returns the trace."""
        sim, srv, info = sprl_sim.start(EXE, os.path.join(tmpdir(self), "s"), 0, record=True, app="template")
        self.addCleanup(sprl_sim.stop, sim, srv)
        time.sleep(0.3)
        sprl_sim.post_input(info["http"], {"key": "track_2", "down": True})
        time.sleep(0.3)
        self.assertEqual(post_trace(info["http"], Origin="http://evil.example")[0].status, 403)
        r, body = post_trace(info["http"])
        self.assertEqual(r.status, 200)
        self.assertEqual(r.getheader("Content-Disposition"), 'attachment; filename="template.sprltrace"')
        lines = [json.loads(l) for l in body.decode().splitlines()]
        self.assertEqual(lines[0]["app"], "template")
        self.assertEqual([l["in"] for l in lines if "in" in l], [{"key": "track_2", "down": True}])
        rc, out = self.replay(lines)
        self.assertEqual(rc, 0, out)

    def test_record_session_replay_and_mutations(self):
        """`sprl run --record`: a scripted live session (fader, then Track 1 + 4 held 1.5 s:
        launcher exit 10), written as the sim stops, replays to PASS; mutations FAIL."""
        d = tmpdir(self)
        sim_dir, trace = os.path.join(d, "s"), os.path.join(d, "live.sprltrace")
        p = subprocess.Popen([sys.executable, os.path.join(TOOLS, "sprl_sim.py"), "serve", EXE, "--sim-dir", sim_dir,
                              "--http-port", "0", "--record", trace, "--app", "template"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        self.addCleanup(lambda: p.poll() is None and (p.kill(), p.wait()))
        run = os.path.join(sim_dir, "run.json")
        end = time.monotonic() + 20
        while not (os.path.exists(run) and os.path.getsize(run)):
            self.assertIsNone(p.poll(), "server exited")
            self.assertLess(time.monotonic(), end, "no run.json")
            time.sleep(0.05)
        time.sleep(0.05)
        url = sprl_sim.find_live(sim_dir)["http"]
        send = lambda o: sprl_sim.post_input(url, o)  # noqa: E731
        time.sleep(0.4)
        send({"fader": 2, "v": 0.5})
        time.sleep(0.4)
        send({"key": "track_1", "down": True})
        send({"key": "track_4", "down": True})
        time.sleep(1.5)
        send({"key": "track_1", "down": False})
        send({"key": "track_4", "down": False})
        self.assertEqual(p.wait(20), 10)   # the launcher exit ends `sprl run`; the trace is written then
        self.assertIn("wrote %s: 5 inputs" % trace, p.stderr.read())
        p.stderr.close()
        head, body = sprl_sim.load(trace)
        self.assertEqual(head["app"], "template")
        self.assertEqual([l for l in body if "exit" in l][0]["exit"], 10, body)   # the hold reached the launcher exit

        rc, out = self.replay([head] + body)
        self.assertEqual(rc, 0, out)
        self.assertIn("PASS", out)

        # mutation: the Track 1 + 4 press 300 ms later -> the exit (and the ack LEDs) move
        bad = [dict(l, t=l["t"] + 300) if l.get("in", {}).get("down") is True else l for l in body]
        rc, out = self.replay([head] + bad)
        self.assertEqual(rc, 1, out)
        self.assertIn("FAIL", out)

        # mutation: a different app (the sim test build) against the same trace
        if os.path.exists(OTHER):
            rc, out = self.replay([head] + body, OTHER)
            self.assertEqual(rc, 1, out)


if __name__ == "__main__":
    unittest.main()
