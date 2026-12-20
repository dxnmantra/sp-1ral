# SPDX-License-Identifier: Apache-2.0
"""Drive an sp1-sim executable over its bridge (docs/CONTRACTS.md §7). Stdlib only.

    sim = Sim(exe, sim_dir).start([{"at": 1000, "key": "track_1", "down": True}])
    ev = sim.wait(lambda e: e.get("led") == "play_1", timeout_sim_ms=2000)
    code = sim.exit_code()

Runs with --no-rt and --sprl-wait: the firmware boots only once the start script is
sent, so inputs with "at" land at exact sim times. Assert on the events' "t" (sim ms),
never on host time.
"""
import json
import os
import socket
import subprocess
import threading
import time

EXIT_CLEAN, EXIT_EXIT, EXIT_POWEROFF, EXIT_WDT, EXIT_FAULT = 0, 10, 11, 12, 13
HOST_TIMEOUT_S = 60  # only a guard against a hung sim; tests time in sim ms


class Sim:
    def __init__(self, exe, sim_dir, args=()):
        self.exe, self.sim_dir, self.args = exe, os.path.abspath(sim_dir), list(args)
        self.events = []  # every line from the bridge, as dicts (hello first)
        self.proc = self.sock = self.log = None
        self.closed = False
        self._cv = threading.Condition()

    def start(self, script=()):
        """Launch, connect, send `script` (list of input dicts) in one write."""
        os.makedirs(self.sim_dir, exist_ok=True)
        path = os.path.join(self.sim_dir, "bridge.sock")
        if os.path.exists(path):
            os.unlink(path)
        self.log = open(os.path.join(self.sim_dir, "sim.log"), "wb")
        self.proc = subprocess.Popen(
            [self.exe, "--no-rt", "--sprl-wait", "--sprl-dir=" + self.sim_dir] + self.args,
            stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT)
        end = time.monotonic() + 10
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(path)
                break
            except OSError:
                self.sock.close()
                if self.proc.poll() is not None or time.monotonic() > end:
                    raise RuntimeError("sim did not open %s (see %s/sim.log)" % (path, self.sim_dir))
                time.sleep(0.01)
        threading.Thread(target=self._reader, daemon=True).start()
        lines = [json.dumps(o) for o in ([{}] + list(script))]
        self.sock.sendall(("\n".join(lines) + "\n").encode())
        return self

    def _reader(self):
        buf = b""
        while True:
            try:
                data = self.sock.recv(65536)
            except OSError:
                data = b""
            if not data:
                break
            buf += data
            *lines, buf = buf.split(b"\n")
            with self._cv:
                self.events += [json.loads(l) for l in lines if l.strip()]
                self._cv.notify_all()
        with self._cv:
            self.closed = True
            self._cv.notify_all()

    def send(self, obj):
        self.sock.sendall((json.dumps(obj) + "\n").encode())

    def now(self):
        """Latest sim time seen on the bridge (ms), or -1."""
        return max((e["t"] for e in self.events if "t" in e), default=-1)

    def wait(self, pred, timeout_sim_ms):
        """First event matching pred, or None once sim time passes timeout_sim_ms,
        the bridge closes, or the host guard runs out."""
        end = time.monotonic() + HOST_TIMEOUT_S
        i = 0
        with self._cv:
            while True:
                for e in self.events[i:]:
                    if pred(e):
                        return e
                i = len(self.events)
                if self.now() > timeout_sim_ms or self.closed:
                    return None
                if not self._cv.wait(timeout=max(0.0, end - time.monotonic())):
                    return None

    def exit_code(self, timeout_s=HOST_TIMEOUT_S):
        """Sim exit code; a signal counts as FAULT (13). Kills a sim that never exits."""
        try:
            rc = self.proc.wait(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            self.stop()
            raise
        # the process is gone, but its last events may still be in the socket: the reader
        # takes them all before now() / events are read (else a busy host sees an early end)
        with self._cv:
            self._cv.wait_for(lambda: self.closed, timeout=timeout_s)
        return EXIT_FAULT if rc < 0 else rc

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        if self.sock:
            self.sock.close()
        if self.log:
            self.log.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.stop()
