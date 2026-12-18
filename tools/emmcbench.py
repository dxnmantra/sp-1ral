#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Read the emmcbench report from an SP-1 over USB (1209:0005), save it, print the decision.

  tools/emmcbench.py [-o FILE] [--port PORT]   wait for the device's report, save the CSV
  tools/emmcbench.py --parse FILE              summary + decision from a saved CSV

The app prints one line per mode while it runs, then the whole report (from "# report" to
"end") every 10 s, so a host that connects late still gets everything. Columns: see
apps/emmcbench/README.md (COLUMNS below). Decision, from the 8-stream, 8-block rows under
the synthetic audio load (the unloaded rows if the loaded ones are missing):
  bus    m16 if m16 reaches 1500 blk/s, else m32
  voices that bus's rate: < 400 blk/s -> 4, < 780 -> 6, else 8
"""
import argparse
import csv
import io
import sys
import time

USB_VID, USB_PID = 0x1209, 0x0005
COLUMNS = ("mode,bus,chunk,streams,load,secs,requests,blocks,blk_s,kb_s,lat_p50_us,lat_p99_us,"
           "lat_max_us,crc_errors,timeouts,burst_aborts,fallbacks,read_errors,cpu_pct,"
           "cpu_us_per_blk").split(",")
M16_MIN, VOICES_6, VOICES_4 = 1500, 780, 400


class BenchError(Exception):
    pass


def parse(text):
    """-> (meta dict from the '# sp-1ral emmcbench' line, rows by mode, best (mode, blk_s))."""
    meta, rows, best = {}, {}, None
    lines = text.splitlines()
    if "# report" in lines:   # the last complete report wins over the running lines
        lines = lines[len(lines) - 1 - lines[::-1].index("# report"):]
    for line in lines:
        line = line.strip()
        if line.startswith("# sp-1ral emmcbench"):
            meta = dict(kv.split("=", 1) for kv in line.split()[3:] if "=" in kv)
            meta["version"] = line.split()[3] if len(line.split()) > 3 else ""
        elif line.startswith("best,"):
            _, mode, rate = line.split(",")
            best = (mode, int(rate))
        elif line and not line.startswith(("#", "mode,", "end")):
            f = next(csv.reader(io.StringIO(line)))
            if len(f) != len(COLUMNS):
                raise BenchError(f"bad row ({len(f)} columns): {line}")
            r = dict(zip(COLUMNS, f))
            for k in COLUMNS[2:]:
                r[k] = int(r[k])
            rows[r["mode"]] = r
    if not rows:
        raise BenchError("no result rows")
    return meta, rows, best


def rate(rows, bus):
    for name in (f"{bus}-c8-n8-load", f"{bus}-c8-n8"):
        if name in rows and rows[name]["read_errors"] != 0xFFFFFFFF:
            return rows[name]["blk_s"], name
    return None, None


def decide(rows):
    """-> dict(bus, voices, rate, row)."""
    m16, m16_row = rate(rows, "m16")
    if m16 is not None and m16 >= M16_MIN:
        bus, r, row = "m16", m16, m16_row
    else:
        r, row = rate(rows, "m32")
        bus = "m32"
        if r is None:
            raise BenchError("no m16/m32 8-stream rows")
    voices = 4 if r < VOICES_4 else 6 if r < VOICES_6 else 8
    return dict(bus=bus, voices=voices, rate=r, row=row)


def summary(meta, rows, best):
    out = [f"capacity {meta.get('capacity', '?')} blocks, area {meta.get('area', '?')}, "
           f"{meta.get('mode_sec', '?')} s per mode, {len(rows)} modes"]
    out.append(f"{'mode':<22}{'blk/s':>7}{'p50':>7}{'p99':>7}{'max':>8}{'crc':>5}{'err':>5}{'cpu%':>5}")
    for r in rows.values():
        out.append(f"{r['mode']:<22}{r['blk_s']:>7}{r['lat_p50_us']:>7}{r['lat_p99_us']:>7}"
                   f"{r['lat_max_us']:>8}{r['crc_errors']:>5}{r['read_errors']:>5}{r['cpu_pct']:>5}")
    if best:
        out.append(f"best: {best[0]} {best[1]} blk/s")
    d = decide(rows)
    out.append(f"decision: bus {d['bus']}, {d['voices']} voices ({d['row']}: {d['rate']} blk/s)")
    return "\n".join(out)


def open_serial(port=None):
    try:
        import serial
        from serial.tools import list_ports
    except ImportError:
        raise BenchError("pyserial is missing: uv pip install pyserial") from None
    if port is None:
        hits = [p.device for p in list_ports.comports() if (p.vid, p.pid) == (USB_VID, USB_PID)]
        if not hits:
            raise BenchError(f"no emmcbench found ({USB_VID:04x}:{USB_PID:04x}). Start it "
                             "from the launcher menu, or pass --port")
        if len(hits) > 1:
            raise BenchError(f"more than one {USB_VID:04x}:{USB_PID:04x} device: {hits}; pass --port")
        port = hits[0]
    return serial.Serial(port, 115200, timeout=0.5)   # baud is ignored by CDC ACM


def capture(s, timeout):
    """Read until a full report ('# report' ... 'end'); echo running lines."""
    buf, report, end = b"", None, time.monotonic() + timeout
    while time.monotonic() < end:
        buf += s.read(4096)
        *lines, buf = buf.split(b"\n")
        for raw in lines:
            line = raw.decode(errors="replace").rstrip("\r")
            if line == "# report":
                report = []
            if report is not None:
                report.append(line)
                if line == "end":
                    return "\n".join(report) + "\n"
            elif line:
                print(line, flush=True)
    raise BenchError(f"no complete report in {timeout} s")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--parse", metavar="FILE", help="offline: summarize a saved CSV")
    ap.add_argument("-o", "--out", default="emmcbench.csv", help="save the report here")
    ap.add_argument("--port")
    ap.add_argument("--timeout", type=float, default=4 * 3600, help="seconds to wait (default 4 h)")
    a = ap.parse_args(argv)
    try:
        if a.parse:
            with open(a.parse) as f:
                text = f.read()
        else:
            s = open_serial(a.port)
            try:
                text = capture(s, a.timeout)
            finally:
                s.close()
            with open(a.out, "w") as f:
                f.write(text)
            print(f"saved {a.out}")
        print(summary(*parse(text)))
    except (BenchError, OSError) as e:
        print(f"emmcbench: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
