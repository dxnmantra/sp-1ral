# SPDX-License-Identifier: Apache-2.0
"""emmcbench.py: report parsing and the bus / voice decision (no device)."""
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import emmcbench as eb  # noqa: E402

HEAD = "# sp-1ral emmcbench 0.1.0 capacity=7733248 area=7569408 mode_sec=60\n" + ",".join(eb.COLUMNS) + "\n"


def row(mode, blk_s, err=0):
    bus = mode.split("-")[0]
    return f"{mode},{bus},8,8,1,60,100,{blk_s * 60},{blk_s},{blk_s // 2},500,900,4000,0,0,0,0,{err},40,300\n"


def report(m16, m32, running=""):
    return (running + "# report\n" + HEAD + row("m16-c8-n8-load", m16) + row("m32-c8-n8-load", m32)
            + f"best,m32-c8-n8-load,{m32}\nend\n")


class Decide(unittest.TestCase):
    def check(self, m16, m32, bus, voices):
        meta, rows, best = eb.parse(report(m16, m32))
        d = eb.decide(rows)
        self.assertEqual((d["bus"], d["voices"]), (bus, voices))

    def test_rules(self):
        self.check(1500, 2000, "m16", 8)
        self.check(1499, 2000, "m32", 8)
        self.check(900, 779, "m32", 6)
        self.check(900, 780, "m32", 8)
        self.check(100, 399, "m32", 4)

    def test_unloaded_fallback_and_unavailable_bus(self):
        text = HEAD + row("m16-c8-n8", 1600) + row("m16-c8-n8-load", 0, err=4294967295) + row("m32-c8-n8", 1000)
        d = eb.decide(eb.parse(text)[1])
        self.assertEqual((d["bus"], d["row"]), ("m16", "m16-c8-n8"))


class Parse(unittest.TestCase):
    def test_last_report_wins(self):
        text = HEAD + row("m16-c8-n8-load", 5) + report(1600, 1700) + report(1700, 1800)
        meta, rows, best = eb.parse(text)
        self.assertEqual(meta["capacity"], "7733248")
        self.assertEqual(rows["m16-c8-n8-load"]["blk_s"], 1700)
        self.assertEqual(best, ("m32-c8-n8-load", 1800))

    def test_bad_rows(self):
        with self.assertRaises(eb.BenchError):
            eb.parse(HEAD + "m16-c8-n8,m16,8\n")
        with self.assertRaises(eb.BenchError):
            eb.parse(HEAD)

    def test_cli_parse(self):
        with tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False) as f:
            f.write(report(1600, 1700))
        try:
            self.assertEqual(eb.main(["--parse", f.name]), 0)
        finally:
            os.unlink(f.name)


if __name__ == "__main__":
    unittest.main()
