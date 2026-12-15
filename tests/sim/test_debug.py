# SPDX-License-Identifier: Apache-2.0
"""WP2 debug kit on the sim: the template (CONFIG_SPRL_DEBUG=y) answers its shell over the
native pty UART, driven by tools/sprl_debug.py. Run via tests/sim/run.sh, which builds the
template; the eMMC variant and an sp1 template (build-only) are built here
(incremental)."""
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
from simlib import Sim  # noqa: E402
import sprl_debug as sd  # noqa: E402

WS = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
BUILD = os.environ.get("SPRL_SIM_BUILD", os.path.join(WS, "build", "sim"))
TEMPLATE = BUILD + "-template/zephyr/zephyr.exe"
EMMC = BUILD + "-debug-emmc"
EMMC_BLOCKS, LIB_START = 7733248, 7602176   # CONTRACTS §4 / §7
FORBIDDEN = ("DEVMEM_SHELL", "FLASH_SHELL", "KERNEL_SHELL", "KERNEL_THREAD_SHELL_SUSPEND",
             "KERNEL_THREAD_SHELL_RESUME", "KERNEL_THREAD_SHELL_KILL", "DEVICE_SHELL", "DATE_SHELL")


def pty_of(sim, timeout=10):
    """The UART pty native_sim prints at boot ("uart connected to pseudotty: ...")."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        with open(os.path.join(sim.sim_dir, "sim.log")) as f:
            m = re.search(r"connected to pseudotty: (\S+)", f.read())
        if m:
            return m.group(1)
        time.sleep(0.02)
    raise AssertionError("no pty line in sim.log")


class DebugSimTest(unittest.TestCase):
    def sim(self, exe, args=(), emmc=None):
        d = tempfile.mkdtemp(prefix="sprl-dbg-")  # short path: socket limit is 100 B
        self.addCleanup(shutil.rmtree, d, True)
        if emmc:
            with open(os.path.join(d, "emmc.img"), "wb") as f:
                f.truncate(EMMC_BLOCKS * 512)
                for lba, data in emmc.items():
                    f.seek(lba * 512)
                    f.write(data)
        s = Sim(exe, d, args).start()
        self.addCleanup(s.stop)
        return pty_of(s)

    def test_sprl_info(self):
        pty = self.sim(TEMPLATE, ["--sprl-resetreas=0x1"])
        info = dict(l.split(": ", 1) for l in sd.shell(pty, "sprl info").splitlines())
        self.assertEqual(info["build"].split()[:1], ["zephyr"])
        self.assertIn("native_sim/native/64", info["build"])
        self.assertEqual(info["tag"], "crc32 0x00000000 size 0")   # native_sim is not sealed
        self.assertEqual(info["reset"], "0x00000001")
        self.assertTrue(info["handoff"].startswith("empty "))
        self.assertGreaterEqual(int(info["uptime"].split()[0]), 0)

    def test_tool_doctor_and_stats(self):
        pty = self.sim(TEMPLATE)
        for argv, want in ((["doctor", "--port", pty], "reset: 0x00000004"),
                           (["stats", "--port", pty], " main ")):
            out = io.StringIO()
            with redirect_stdout(out):
                self.assertEqual(sd.main(argv), 0, argv)
            self.assertIn(want, out.getvalue(), argv)

    def test_forbidden_shells_off(self):
        """D-035/D-037: no memory/flash shell and nothing that stops threads or reboots,
        on the sim (commands answered) and on sp1 (build-only, .config + map)."""
        sp1 = BUILD + "-debug-sp1"
        r = subprocess.run(["sprl", "build", "-b", "sp1", "-d", sp1,
                            os.path.join(WS, "sp-1ral", "apps", "template")],
                           cwd=WS, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        for d in (os.path.dirname(TEMPLATE), sp1 + "/zephyr"):
            with open(os.path.join(d, ".config")) as f:
                cfg = f.read()
            self.assertIn("CONFIG_SPRL_DEBUG=y", cfg, d)
            for sym in FORBIDDEN:
                self.assertNotIn("CONFIG_%s=y" % sym, cfg, d)
        with open(sp1 + "/zephyr/zephyr.map") as f:
            m = f.read()
        for fn in ("cmd_kernel_reboot_cold", "cmd_kernel_thread_kill", "cmd_kernel_thread_suspend",
                   "cmd_device_init", "cmd_date_set"):
            self.assertNotIn(fn, m)
        pty = self.sim(TEMPLATE)
        for cmd in ("devmem", "flash", "kernel reboot", "kernel thread kill", "kernel thread suspend",
                    "device init", "date set"):
            self.assertIn("command not found", sd.shell(pty, cmd), cmd)
        self.assertNotIn("emmc", sd.shell(pty, "sprl"))   # peek needs CONFIG_SPRL_EMMC
        rows = sd.shell(pty, "sprl threads").splitlines()
        self.assertTrue(any(r.split()[0].lstrip("*") == "main" for r in rows[1:]), rows)

    def test_emmc_peek(self):
        r = subprocess.run(["sprl", "build", "-b", "native_sim/native/64", "-S", "sp1-sim",
                            "-d", EMMC, os.path.join(WS, "sp-1ral", "apps", "template"), "--",
                            "-DCONFIG_SPRL_EMMC=y"], cwd=WS, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        blk = bytes(range(256)) * 2
        pty = self.sim(EMMC + "/zephyr/zephyr.exe", emmc={LIB_START: blk})
        dump = sd.shell(pty, "sprl emmc peek %d" % LIB_START)
        rows = re.findall(r"^([0-9A-F]{8}): ((?:[0-9a-f]{2} +)+)", dump, re.M)
        got = b"".join(bytes.fromhex(h) for _, h in rows)
        self.assertEqual(got, blk)
        self.assertIn("out of range", sd.shell(pty, "sprl emmc peek %d" % EMMC_BLOCKS))
        self.assertIn("bad lba", sd.shell(pty, "sprl emmc peek 12x"))
        self.assertIn("bad lba", sd.shell(pty, "sprl emmc peek -1"))


if __name__ == "__main__":
    unittest.main()
