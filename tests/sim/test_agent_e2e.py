# SPDX-License-Identifier: Apache-2.0
"""Agent server end to end over stdio: a scripted MCP client drives tools/sprl_agent.py
(sim target, --allow device-write). Needs the sim build from tests/sim/run.sh; skips without
it. Timing asserts use the bridge's sim time "t"."""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
WS = os.path.dirname(REPO)
BUILD = os.environ.get("SPRL_SIM_BUILD", os.path.join(WS, "build", "sim"))
TEMPLATE = BUILD + "-template/zephyr/zephyr.exe"
AGENT = os.path.join(REPO, "tools", "sprl_agent.py")
sys.path.insert(0, os.path.join(REPO, "tools"))
import sprl_agent  # noqa: E402
import sprl_pack  # noqa: E402


@unittest.skipUnless(os.path.exists(TEMPLATE), "no sim build (%s); run tests/sim/run.sh" % TEMPLATE)
class AgentE2E(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.adir = os.path.join(self.tmp, "agent")
        self.env = dict(os.environ, SPRL_AGENT_DIR=self.adir)
        self.p = subprocess.Popen([sys.executable, AGENT, "mcp", "--allow", "device-write", "--root", self.tmp],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=self.env)
        self.n = 0

    def tearDown(self):
        self.p.stdin.close()
        self.p.wait(30)
        self.p.stdout.close()
        shutil.rmtree(self.tmp)

    def rpc(self, method, **params):
        self.n += 1
        params["_meta"] = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                           "io.modelcontextprotocol/clientInfo": {"name": "e2e", "version": "1"}}
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        r = json.loads(self.p.stdout.readline())
        self.assertEqual(r["id"], self.n)
        self.assertNotIn("error", r, r)
        return r["result"]

    def call(self, tool, **args):
        return self.rpc("tools/call", name=tool, arguments=args)

    def ok(self, tool, **args):
        r = self.call(tool, **args)
        self.assertFalse(r["isError"], r)
        return r["structuredContent"]

    def resource(self, uri):
        return self.rpc("resources/read", uri=uri)["contents"][0]["text"]

    def test_sim_install_and_flash(self):
        self.assertIn("2026-07-28", self.rpc("server/discover")["supportedVersions"])

        # sim: start, press track_1, wait for an LED event after the press (sim time)
        h = self.ok("sprl.run", exe=TEMPLATE)["handle"]
        t_press = self.ok("sprl.preview.press", key="track_1")["t"]
        since, led = 0, None
        for _ in range(50):
            ev = self.ok("sprl.job.events", handle=h, since=since, wait_ms=200)
            since = ev["next"]
            led = next((e for e in ev["lines"] if "led" in e and e["t"] >= t_press), None)
            if led or ev["closed"]:
                break
        self.assertIsNotNone(led, "no LED event after the press")
        self.assertIn(led["led"], json.loads(self.resource("sprl://sim/state"))["leds"])
        self.ok("sprl.job.stop", handle=h)

        # flash: confirm is always denied; the dry run counts packets
        r = self.call("sprl.device.flash", bin="build/nope/zephyr/zephyr.bin", confirm=True)
        self.assertTrue(r["isError"])
        self.assertEqual(r["structuredContent"]["decision"], "denied")
        d = os.path.join(self.tmp, "fw", "zephyr")
        os.makedirs(d)
        with open(os.path.join(d, "zephyr.bin"), "wb") as f:
            f.write(struct.pack("<II", 0x20003A08, 0x20101) + bytes(5000))
        with open(os.path.join(d, ".config"), "w") as f:
            f.write("CONFIG_FLASH_LOAD_OFFSET=0x20000\n")
        self.assertGreater(self.ok("sprl.device.flash", bin=os.path.join(d, "zephyr.bin"))["packets"], 3)

        # install: dry run, then confirm into the fake eMMC, then list
        if not shutil.which("cc"):
            self.skipTest("no cc for the installer simulator")
        img = bytearray((i * 7) & 0xFF for i in range(20000))
        img[:8] = struct.pack("<II", 0x20010000, 0x30009)
        struct.pack_into("<IHH", img, 0x100, 0x4C525053, 1, 16)
        sprl = os.path.join(self.tmp, "e2e.sprl")
        with open(sprl, "wb") as f:
            f.write(sprl_pack.pack(bytes(img), "e2e", "1.0", 0x11))
        r = self.ok("sprl.install", target=sprl, slot=5)
        self.assertEqual((r["dry_run"], r["decision"]), (True, "dry-run"))
        self.assertIsNone(json.loads(self.resource("sprl://library"))[5])
        r = self.ok("sprl.install", target=sprl, slot=5, confirm=True)
        self.assertEqual(r["decision"], "flag")
        self.assertEqual(json.loads(self.resource("sprl://library"))[5]["name"], "e2e")

        audit = [json.loads(x) for x in self.resource("sprl://log/audit").splitlines()]
        self.assertIn(("sprl.device.flash", "denied"), [(a["tool"], a["decision"]) for a in audit])

    def test_flash_with_typed_approval(self):
        """`sprl agent approve` attached: a wrong word denies, ERASE runs the FakePort flash."""
        self.rpc("server/discover")   # the server is up, agent.json written
        info = sprl_agent.read_run(self.adir)
        self.assertIsNotNone(info)
        ap = subprocess.Popen([sys.executable, AGENT, "approve"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              text=True, env=self.env)
        watchdog = threading.Timer(90, lambda: (ap.kill(), self.p.kill()))
        watchdog.start()
        self.addCleanup(watchdog.cancel)

        def until_line(want):
            for line in ap.stdout:
                if want in line:
                    return
            self.fail("approver ended before %r" % want)
        until_line("approver attached")
        d = os.path.join(self.tmp, "fw", "zephyr")
        os.makedirs(d)
        with open(os.path.join(d, "zephyr.bin"), "wb") as f:
            f.write(struct.pack("<II", 0x20003A08, 0x20101) + bytes(5000))
        with open(os.path.join(d, ".config"), "w") as f:
            f.write("CONFIG_FLASH_LOAD_OFFSET=0x20000\n")
        for word, want in (("erase", "denied"), ("ERASE", "approved")):
            self.n += 1
            self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": "tools/call", "params": {
                "name": "sprl.device.flash", "arguments": {"bin": os.path.join(d, "zephyr.bin"), "confirm": True,
                                                          "reason": "e2e"}}}) + "\n")
            self.p.stdin.flush()
            until_line("Type ERASE to approve")
            ap.stdin.write(word + "\n")
            ap.stdin.flush()
            r = json.loads(self.p.stdout.readline())["result"]
            self.assertEqual(r["structuredContent"]["decision"], want, r)
        self.assertFalse(r["isError"], r)
        self.assertEqual(r["structuredContent"]["flashed"], "te_flash.FakePort (sim)")
        self.assertGreater(r["structuredContent"]["packets"], 3)
        ap.stdin.write("q\n")
        ap.stdin.close()
        self.assertEqual(ap.wait(30), 0)
        ap.stdout.close()
        audit = [json.loads(x) for x in self.resource("sprl://log/audit").splitlines()]
        out = [(a["decision"], a.get("approver")) for a in audit
               if a.get("tool") == "sprl.device.flash" and a.get("phase") == "outcome"]
        self.assertEqual(out, [("denied", "control-http/tty"), ("approved", "control-http/tty")])


if __name__ == "__main__":
    unittest.main()
