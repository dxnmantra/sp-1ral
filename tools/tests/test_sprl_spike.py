# SPDX-License-Identifier: Apache-2.0
"""tools/sprl_spike.py (`sprl spike`): the spike day-1 steps over serial, against a fake spike
shell on a pty pair. No device. The step table and the log entry are pinned to the device
page's JS by tools/web/test/run.mjs."""
import contextlib
import io
import json
import os
import shutil
import sys
import tempfile
import threading
import time
import tty
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import sprl_spike as sk  # noqa: E402


class FakeSpike:
    """Echoes each line, prints `out <cmd>` and a colored prompt; after a command in `gone`
    only echoes it and closes the master (the device going away)."""

    def __init__(self, gone=()):
        self.master, self.slave = os.openpty()   # the slave stays open: else the master reads EIO
        tty.setraw(self.slave)
        self.path = os.ttyname(self.slave)
        self.got, self.gone = [], set(gone)
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        buf = b""
        try:
            while True:
                b = os.read(self.master, 1024)
                if not b:
                    return
                buf += b
                while b"\r" in buf:
                    line, buf = buf.split(b"\r", 1)
                    cmd = line.decode()
                    self.got.append(cmd)
                    if cmd in self.gone:   # echoes, then resets
                        os.write(self.master, (cmd + "\r\n").encode())
                        time.sleep(0.2)
                        os.close(self.master)
                        return
                    os.write(self.master, ("%s\r\nout %s\r\n\x1b[1;32mspike> \x1b[m" % (cmd, cmd)).encode())
        except OSError:
            return

    def close(self):
        for fd in (self.master, self.slave):
            try:
                os.close(fd)
            except OSError:
                pass


class Spike(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="sprl-spike-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.run_file = os.path.join(self.dir, "run.json")

    def main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = sk.main(list(argv))
        return rc, out.getvalue(), err.getvalue()

    def caps(self):
        with open(self.run_file) as f:
            return json.load(f)["captures"]

    def fake(self, gone=()):
        f = FakeSpike(gone)
        self.addCleanup(f.close)
        return f

    def test_table(self):
        self.assertIn("2.1", sk.STEP_KEYS)
        self.assertNotIn(sk.SELFWRITE, sk.STEP_KEYS)
        self.assertEqual(sk.ACTIONS[sk.SELFWRITE]["cmds"], ["spike selfwrite"])
        self.assertTrue(all(sk.ACTIONS[k].get("cmds") for k in sk.STEP_KEYS))   # no note-only actions

    def test_step_captures_and_logs(self):
        f = self.fake()
        log = os.path.join(self.dir, "entry.md")
        rc, out, err = self.main("step", "2.1", "--port", f.path, "--run", self.run_file, "--log", log)
        self.assertEqual(rc, 0, err)
        self.assertEqual(f.got, ["spike all"])
        self.assertIn("spike> spike all\nout spike all", out)
        self.assertEqual(self.caps(), {"first boot": "spike> spike all\nout spike all"})
        rc, _, _ = self.main("step", "2.2", "--port", f.path, "--run", self.run_file)
        self.assertEqual(f.got, ["spike all", "spike ff000 full"])
        with open(log) as fh:
            self.assertIn("first boot (`spike all`):\n```\nspike> spike all\nout spike all\n```", fh.read())
        rc, out, _ = self.main("log", "--run", self.run_file, "--date", "2026-12-16", "--sha", "abc")
        self.assertEqual(out, sk.log_entry({"date": "2026-12-16", "sha": "abc"}, self.caps()))
        self.assertIn("T4 after flash 1 (`spike ff000 full`):\n```\nspike> spike ff000 full\nout spike ff000 full\n```", out)

    def test_multi_command_action_and_reset(self):
        f = self.fake(gone={"spike reboot"})
        with mock.patch.object(sk, "RESET_S", 5.0):
            rc, out, err = self.main("step", "5.1", "--port", f.path, "--run", self.run_file)
        self.assertEqual(rc, 0, err)
        self.assertEqual(f.got, ["spike ramfill", "spike reboot"])   # reset: returns when the port goes away
        self.assertIn("resets or powers off", out)
        caps = self.caps()
        self.assertEqual(caps["T2/T3 soft"], "spike> spike ramfill\nout spike ramfill\nspike> spike reboot")

    def test_selfwrite_needs_yes(self):
        boom = mock.Mock(side_effect=AssertionError("port opened"))
        with mock.patch.object(sk.dbg, "open_tty", boom), mock.patch.object(sk.dbg, "find_ports", boom):
            rc, out, _ = self.main("selfwrite", "--run", self.run_file)
        self.assertEqual(rc, 0)
        self.assertIn("dry run", out)
        self.assertIn("MOD1", out)
        boom.assert_not_called()
        self.assertFalse(os.path.exists(self.run_file))
        f = self.fake()
        rc, _, err = self.main("selfwrite", "--yes", "--port", f.path, "--run", self.run_file)
        self.assertEqual(rc, 0, err)
        self.assertEqual(f.got, ["spike selfwrite"])

    def test_refusals(self):
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            sk.main(["step", sk.SELFWRITE])   # selfwrite is its own command, with --yes
        with mock.patch.object(sk.dbg, "find_ports", return_value=[]):
            self.assertEqual(self.main("step", "2.1", "--run", self.run_file)[0], 2)
        with mock.patch.object(sk.dbg, "find_ports", return_value=["/dev/a", "/dev/b"]):
            rc, _, err = self.main("step", "2.1", "--run", self.run_file)
        self.assertEqual(rc, 1)
        self.assertIn("more than one spike", err)
        with mock.patch.object(sk.dbg, "find_ports", return_value=[]) as fp:
            self.main("step", "2.1", "--run", self.run_file)
        fp.assert_called_with({(0x1209, 0x0005)})


if __name__ == "__main__":
    unittest.main()
