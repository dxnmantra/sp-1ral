#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""App gate on the Renode SP-1 model: launcher at 0x20000 + an app at 0x30000, headless.

usage: emu/gate-apps.py [PREFIX] [-c CASE ...] [-j JOBS]
  PREFIX  build dir prefix (default $WS/build/gate): uses PREFIX-launcher, PREFIX-midi,
          PREFIX-template, PREFIX-installer, PREFIX-engine, PREFIX-sp66, PREFIX-wakes,
          PREFIX-emmcbench, PREFIX-sp-1ll, PREFIX-sp-1ll-rk (sp1 builds, see emu/README.md).
The model has no eMMC: the installer answers without a card, and the engine finds no mods
(an empty menu), so its cases cover the engine's own loop, input, WDT channel and stall path;
emmcbench's init fails, so its cases cover the no-card loop and the kit's exit/power-off hooks.
It has no codecs either: sp66's codec setup is skipped (forced ready) and its I2S runs on the
Sp1I2s model, so its audio loop, fader scans and exit/power-off teardown run. Wakes runs
unhooked: its codec setup fails on the empty bus and its audio thread streams to Sp1I2s anyway.
sp-1ll runs unhooked too: no card, so no song; its clock, controls and exit gate still run, and
its audio thread streams silence to Sp1I2s.
Exit 0 = every case passed. Logs: $WS/build/emu-gate/<case>.{resc,log}.

Cases (times are virtual):
  a-<app>     ADC START->STARTED with no delay (`adc StartedImmediate true`) + 60 s of Track
              ladder, rocker and fader chatter (midi: + Function taps, MIDI forced ready;
              sp66, wakes: + Function taps and rocker). Pass: no WDT reset, SAADC conversions
              grow every second, keys reach input_report in every 10 s window (sp66: and its
              audio loop and fader scans kept running; wakes: >= 25000 Sp1I2s blocks).
  c-<app>     ADC END dropped (`adc DropEnd true`): the system workqueue stalls in adc-keys.
              Pass: WDT (DOG) reset <= 8 s later into the launcher, which then stays in its
              menu (boot_reason has DOG, no relaunch, no second WDT reset).
  cfn-<app>   same, with Function held from the start of the stall. Pass: DOG reset <= 14 s.
  d-<app>     healthy app, 60 s of light input. Pass: no reset, no WDT timeout.
  e-<app>     sp66, wakes, emmcbench, installer: Track1+Track4 held 2 s, then released. Pass: the app stops its
              audio, exits (GPREGRET2 <- 0x5A) into the launcher menu, no WDT timeout.
  p-<app>     sp66, wakes, emmcbench, installer: Function held 2.5 s (sp66 shuts down at 1.8 s; wakes
              5 s: 3 s hold + 1.3 s animation; emmcbench, installer 4 s: the 3 s power key), then released. Pass: SYSTEM_OFF, no WDT timeout.
              sp-1ll: 5 s (3 s hold + 1 s animation, stopped).
  g-sp-1ll    exit gate: Play (starts), Track1+Track4 held 2 s while playing, released; then
              Function + Play held 1.2 s (stops), Track1+Track4 held 2 s. Pass: no exit during
              the first hold, exit <= 0.5 s after the second release, no WDT timeout.
  s-sp-1ll    stream down: Play (starts), then the frame clock stops (`i2s Stalled true`) for
              good; 2 s later Function + Play held 1.2 s (stop), then Track1+Track4 held 2 s.
              Pass: exit <= 0.5 s after the release, no WDT timeout (the audio thread keeps the
              engine running while the stream is down, and the exit is open: nothing is heard).
  r-sp-1ll    restart (PREFIX-sp-1ll-rk: -S sprl-volpair-test, a stand-in pair level of 2600 mV
              on AIN1): vol+ & vol- held 2.2 s while playing, released. Pass: GPREGRET2 <- 0x00
              within 0.5 s of the release, the launcher relaunches the app (0x5B), no WDT timeout.
  h-sp-1ll    dead-man, live app: Play (starts), then Function held alone. Pass: DOG reset 34 to
              36.5 s after Function went down (CONFIG_SPRL_DEADMAN_MS 30 s + the ~5 s WDT), into
              the launcher's menu.
  hk-sp-1ll   the same hold with Track 2 tapped every 10 s (each press defers the dead-man).
              Pass: no reset before 124 s, DOG reset by 126.5 s (CONFIG_SPRL_DEADMAN_MAX_MS
              120 s: the cap no press moves).
  b-sp-1ll    console boot line (CONFIG_SPRL_CONSOLE_BOOT): Play (starts), then the kit's console
              polls are answered with the line for slot 0 (a hook on cdc_acm_poll_in: the model
              has no USB host). Pass: GPREGRET2 <- 0x80 within 1 s, no WDT timeout, the launcher
              stays (no card: slot 0 can't install, no relaunch).
"""
import argparse
import os
import random
import re
import subprocess
import sys
import zlib
from concurrent.futures import ThreadPoolExecutor

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WS = os.path.dirname(REPO)
SDK = os.environ.get("ZEPHYR_SDK_INSTALL_DIR", os.path.expanduser("~/zephyr-sdk-1.0.1"))
BIN = os.path.join(SDK, "gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-")
RENODE = os.environ.get("RENODE", os.path.join(WS, "tools/renode/renode_1.17.1-portable/renode"))
OUT = os.path.join(WS, "build/emu-gate")

READY = 2.0  # the app runs by then (launcher pass + soft reset take ~0.3 s)
TRACK = [0, 190, 357, 506, 645, 766, 876, 975, 1073, 1156, 1235, 1309, 1374, 1437, 1495, 1547, 1600]
ROCKER = [0, 398, 1190]  # AIN1: none, RW, FF (sp1.dts adc_keys_transport)
PLAY_MV, T14_MV, PAIR_MV = 1600, 1156, 2600  # AIN0 Play, AIN0 Track1+4, AIN1 stand-in pair
DOG = 1 << 1
VT = r"vt=(\d+\.\d+)"


def syms(elf):
    out = subprocess.run([BIN + "nm", "-C", elf], capture_output=True, text=True, check=True).stdout
    return {p[2]: int(p[0], 16) for p in (l.split(None, 2) for l in out.splitlines()) if len(p) == 3}


def key_hook(elf):
    """Log every EV_KEY report (input_report(dev, type, code, value, ...)) with its virtual time."""
    return f'''cpu AddHook {syms(elf)["input_report"]:#x} """from Antmicro.Renode.Logging import LogLevel
r = lambda n: self.GetRegisterUnsafe(n).RawValue
if r(1) == 1:
    self.Log(LogLevel.Error, "KEY code=%d value=%d vt=%.3f" % (r(2), r(3), self.GetMachine().LocalTimeSource.ElapsedVirtualTime.TotalSeconds))
"""'''


def midi_ready(elf):
    """No USB host in the model: call on_midi_ready(NULL, true) once from the main thread
    (hooked after idle_run's k_sleep) and force the MIDI 2.0 alt setting, so the app sends."""
    s = syms(elf)
    dis = subprocess.run([BIN + "objdump", "-d", "-C", "--no-show-raw-insn", elf],
                         capture_output=True, text=True, check=True).stdout
    body = re.search(r"<app::idle_run\(void\*\)>:\n(.*?)\n\n", dis, re.S).group(1).splitlines()
    i = next(i for i, l in enumerate(body) if re.search(r"\bbl\b.*k_sleep", l))
    at = int(body[i + 1].split(":")[0], 16)
    ready = s["g_midi"] + 24                 # MidiController::ready (idle_run: ldrb [r2, #24])
    alt = s["usbd_midi_data_0"] + 0x70       # usbd_midi_data.altsetting
    fn = s["on_midi_ready(device const*, bool)"]
    return [f'''cpu AddHook {at:#x} """from Antmicro.Renode.Peripherals.CPU import RegisterValue
if self.GetMachine().SystemBus.ReadByte({ready:#x}) == 0:
    self.SetRegisterUnsafe(0, RegisterValue.Create(0, 32))
    self.SetRegisterUnsafe(1, RegisterValue.Create(1, 32))
    self.SetRegisterUnsafe(14, RegisterValue.Create({at | 1:#x}, 32))
    self.PC = RegisterValue.Create({fn:#x}, 32)
"""''', f"sysbus WriteByte {alt:#x} 1"]


def codecs_ready(elf):
    """No codecs on the model's I2C bus: sp1_codecs_start() returns 0 at once (sp66), so the
    audio loop runs on the Sp1I2s model and the app scans its faders."""
    at = syms(elf)["sp1_codecs_start"] & ~1
    return [f'''cpu AddHook {at:#x} """from Antmicro.Renode.Peripherals.CPU import RegisterValue
self.SetRegisterUnsafe(0, RegisterValue.Create(0, 32))
self.PC = RegisterValue.Create(self.GetRegisterUnsafe(14).RawValue & ~1, 32)
"""''']

def console_line(elf):
    """No USB host in the model: answer the kit's console polls (cdc_acm_poll_in) with the
    boot line for slot 0 (CONTRACTS §2d), one byte a call, indexed by the parser's own fill
    (struct z_sprl_con: len at +0, skip at +1), then '\\n'."""
    s = syms(elf)
    body = "sprl:boot-slot 0"
    line = f"{body} {zlib.crc32(body.encode()):08x}"
    st = s["con_rx"]
    return f'''cpu AddHook {s["cdc_acm_poll_in"] & ~1:#x} """from Antmicro.Renode.Peripherals.CPU import RegisterValue
b = self.GetMachine().SystemBus
n, skip, line = b.ReadByte({st:#x}), b.ReadByte({st + 1:#x}), "{line}"
b.WriteByte(self.GetRegisterUnsafe(1).RawValue, 10 if skip or n >= len(line) else ord(line[n]))
self.SetRegisterUnsafe(0, RegisterValue.Create(0, 32))
self.PC = RegisterValue.Create(self.GetRegisterUnsafe(14).RawValue & ~1, 32)
"""'''


class Scen:
    def __init__(self, seed):
        self.L, self.t, self.rnd = [], 0.0, random.Random(seed)

    def run(self, sec, step=0.05):
        """Advance; sample the SAADC conversion count at every whole second."""
        for _ in range(max(1, round(sec / step))):
            self.L.append(f'emulation RunFor "{step:.3f}"')
            before, self.t = self.t, self.t + step
            if int(self.t + 1e-6) > int(before + 1e-6):
                self.L += [f'echo "@conv {self.t:.2f}"', "adc Conversions"]

    def chatter(self, sec, rocker=False, fn_taps=0.0, gap=(0.01, 0.02, 0.03, 0.05)):
        end = self.t + sec
        while self.t < end:
            self.L.append(f"adc SetMv 0 {self.rnd.choice(TRACK)}")
            if rocker:
                self.L.append(f"adc SetMv 1 {self.rnd.choice(ROCKER)}")
            for ain in (2, 3, 6, 7):
                self.L.append(f"adc SetMv {ain} {self.rnd.randint(0, 3300)}")
            if self.rnd.random() < fn_taps:
                self.L.append("gpio0 OnGPIO 27 false")
                self.run(0.03, 0.03)
                self.L.append("gpio0 OnGPIO 27 true")
            g = self.rnd.choice(gap)
            self.run(g, min(g, 0.05))
        self.L += ["adc SetMv 0 0", "adc SetMv 1 0"]


def build(case, prefix):
    kind, app = case.split("-", 1)
    lau = f"{prefix}-launcher/zephyr"
    bdir = f"{prefix}-{app}-rk" if kind == "r" else f"{prefix}-{app}"
    elf = f"{bdir}/zephyr/zephyr.elf"
    img = os.path.join(OUT, "empty.bin") if app == "launcher" else f"{bdir}/zephyr/zephyr.bin"
    s = Scen(seed=sum(map(ord, case)))
    s.L = [f"$ff=@{OUT}/ff.bin", f"$stub=@{OUT}/stub.bin", f"$lau=@{lau}/zephyr.elf", f"$app=@{img}",
           f"include @{REPO}/emu/sp1x.resc", "logLevel 2 pwm2", "logLevel 2 pwm3", "logLevel 2 adc",
           key_hook(f"{lau}/zephyr.elf")]
    if app != "launcher":
        s.L.append(key_hook(elf))
    if app == "sp66":
        s.L += codecs_ready(elf)
    if kind == "a" and app == "launcher":
        s.L.append("adc StartedImmediate true")  # the launcher's own boot (no reset follows)
    s.run(READY)
    if app == "midi":
        s.L += midi_ready(elf)
    if kind == "a":
        if app != "launcher":
            s.L.append("adc StartedImmediate true")  # a reset clears it: set once the app runs
        s.chatter(60.0, rocker=app in ("launcher", "sp66", "wakes", "sp-1ll"),
                  fn_taps=0.05 if app in ("midi", "sp66", "wakes", "sp-1ll") else 0.0)
    elif kind in ("c", "cfn"):
        s.chatter(3.0, gap=(0.1, 0.2))
        s.L.append("adc DropEnd true")
        if kind == "cfn":
            s.L.append("gpio0 OnGPIO 27 false")
        s.chatter(14.5 if kind == "cfn" else 8.5, gap=(0.1, 0.2))
        s.L.append("gpio0 OnGPIO 27 true")
        s.run(6.0)  # launcher after the reset: must stay in its menu
    elif kind == "d":
        s.chatter(60.0, gap=(0.5, 1.0))
    elif kind == "e":
        s.run(1.0)
        s.L += ["adc SetMv 0 1156", 'echo "@hold"']  # Track1+Track4 (sp1.dts adc_keys_track)
        s.run(2.0)
        s.L += ["adc SetMv 0 0", f'echo "@release {s.t:.3f}"']
        s.run(4.0)
    elif kind == "p":
        s.run(1.0)
        s.L.append("gpio0 OnGPIO 27 false")
        # wakes: 3 s hold + 1.3 s animation; emmcbench, installer: the 3 s power key
        s.run({"wakes": 5.0, "emmcbench": 4.0, "installer": 4.0, "sp-1ll": 5.0}.get(app, 2.5))
        s.L.append("gpio0 OnGPIO 27 true")
        s.run(3.0)
    elif kind == "g":
        s.run(1.0)
        s.L.append(f"adc SetMv 0 {PLAY_MV}")  # Play: start
        s.run(0.2)
        s.L.append("adc SetMv 0 0")
        s.run(1.0)
        s.L += [f"adc SetMv 0 {T14_MV}", f'echo "@gated {s.t:.3f}"']
        s.run(2.0)
        s.L += ["adc SetMv 0 0", f'echo "@ungated {s.t:.3f}"']
        s.run(1.0)
        s.L.append("gpio0 OnGPIO 27 false")  # Function, then Play: stop after 1 s
        s.run(0.1)
        s.L.append(f"adc SetMv 0 {PLAY_MV}")
        s.run(1.2)
        s.L += ["adc SetMv 0 0", "gpio0 OnGPIO 27 true"]
        s.run(0.5)
        s.L.append(f"adc SetMv 0 {T14_MV}")
        s.run(2.0)
        s.L += ["adc SetMv 0 0", f'echo "@release {s.t:.3f}"']
        s.run(3.0)
    elif kind == "s":
        s.run(1.0)
        s.L.append(f"adc SetMv 0 {PLAY_MV}")  # Play: start
        s.run(0.2)
        s.L.append("adc SetMv 0 0")
        s.run(1.0)
        s.L += ["logLevel 2 i2s", "i2s Stalled true"]
        s.run(2.0)
        s.L.append("gpio0 OnGPIO 27 false")  # Function, then Play: stop after 1 s
        s.run(0.1)
        s.L.append(f"adc SetMv 0 {PLAY_MV}")
        s.run(1.2)
        s.L += ["adc SetMv 0 0", "gpio0 OnGPIO 27 true"]
        s.run(0.5)
        s.L.append(f"adc SetMv 0 {T14_MV}")
        s.run(2.0)
        s.L += ["adc SetMv 0 0", f'echo "@release {s.t:.3f}"']
        s.run(3.0)
    elif kind in ("h", "hk"):
        s.run(1.0)
        s.L.append(f"adc SetMv 0 {PLAY_MV}")  # Play: start (stopped, Function alone powers off)
        s.run(0.2)
        s.L.append("adc SetMv 0 0")
        s.run(1.0)
        s.L += ["gpio0 OnGPIO 27 false", f'echo "@fn {s.t:.3f}"']
        for _ in range(13 if kind == "hk" else 4):
            s.run(9.8)
            if kind == "hk":
                s.L.append(f"adc SetMv 0 {TRACK[2]}")  # Track 2
            s.run(0.2)
            s.L.append("adc SetMv 0 0")
        s.L.append("gpio0 OnGPIO 27 true")
        s.run(6.0)  # launcher after the reset: must stay in its menu
    elif kind == "b":
        s.run(1.0)
        s.L.append(f"adc SetMv 0 {PLAY_MV}")  # Play: start (the line works while playing)
        s.run(0.2)
        s.L.append("adc SetMv 0 0")
        s.run(1.0)
        s.L += [console_line(elf), f'echo "@line {s.t:.3f}"']
        s.run(4.0)
    elif kind == "r":
        s.run(1.0)
        s.L.append(f"adc SetMv 0 {PLAY_MV}")
        s.run(0.2)
        s.L.append("adc SetMv 0 0")
        s.run(1.0)
        s.L.append(f"adc SetMv 1 {PAIR_MV}")
        s.run(2.2)
        s.L += ["adc SetMv 1 0", f'echo "@release {s.t:.3f}"']
        s.run(4.0)
    if app == "sp-1ll" and kind in ("a", "d"):  # sp1ll_diag (sp-1ll main.c)
        d = syms(elf)["sp1ll_diag"]
        for tag, off in (("blocks", 0), ("status", 28), ("song", 32)):
            s.L += [f'echo "@sp1ll_{tag}"', f"sysbus ReadDoubleWord {d + off:#x}"]
    if app == "sp66" and kind in ("a", "d"):  # tr66_sp1_diagnostics (sp66 main.c)
        d = syms(elf)["tr66_sp1_diagnostics"]
        for tag, off in (("stage", 16), ("status", 12), ("scans", 24), ("blocks", 28)):
            s.L += [f'echo "@sp66_{tag}"', f"sysbus ReadDoubleWord {d + off:#x}"]
    if app == "wakes" and kind in ("a", "d"):  # TXPTRUPD events of the Sp1I2s model
        s.L += ['echo "@i2s_blocks"', "i2s Blocks"]
    s.L += ['echo "@timeouts"', "wdt Timeouts", 'echo "@boot_reason"',
            f"sysbus ReadDoubleWord {syms(lau + '/zephyr.elf')['boot_reason']:#x}",
            'echo "@pc"', "cpu PC", "quit"]
    return s


def check(case, log):
    kind, app = case.split("-", 1)
    text = open(log, errors="replace").read()
    lines = text.splitlines()

    def after(tag):  # the value printed after an echo tag
        i = next((i for i, l in enumerate(lines) if l.strip() == tag), None)
        return None if i is None else after_line(lines, i)

    wdt = [float(x) for x in re.findall(r"WDT TIMEOUT.*?" + VT, text)]
    resets = [(int(a, 16), float(b)) for a, b in re.findall(r"SP1 reset: RESETREAS=0x([0-9A-F]+).*?" + VT, text)]
    launches = [float(x) for x in re.findall(r"GPREGRET2 <- 0x5B " + VT, text)]
    keys = [float(x) for x in re.findall(r"KEY code=\d+ value=1 " + VT, text)]
    off = [float(x) for x in re.findall(r"SYSTEM_OFF entered.*?" + VT, text)]
    conv = []
    for i, l in enumerate(lines):
        m = re.fullmatch(r"@conv (\d+\.\d+)", l.strip())
        if m:
            v = after_line(lines, i)
            if v is not None:
                conv.append((float(m.group(1)), v))
    fails, info = [], []
    if "quit" not in text and "Renode is quitting" not in text:
        fails.append("run did not finish")
    if kind in ("a", "d"):
        t0 = READY + 1
        if wdt:
            fails.append(f"WDT timeout at {wdt}")
        late = [t for _, t in resets if t > 0.6]
        if late:
            fails.append(f"reset at {late}")
        if off:
            fails.append(f"SYSTEM_OFF at {off}")
        pc = after("@pc")
        if pc is None or (pc < 0x30000) != (app == "launcher"):
            fails.append(f"final PC {pc} not in the {'launcher' if app == 'launcher' else 'app'}")
        stuck = [t for (t, v), (_, pv) in zip(conv[1:], conv) if t >= t0 and v <= pv]
        if stuck:
            fails.append(f"SAADC conversions stalled at t={stuck[:5]}")
        end = conv[-1][0] if conv else 0
        if kind == "a":
            empty = [w for w in range(int(t0), int(end) - 9, 10) if not any(w <= k < w + 10 for k in keys)]
            if empty:
                fails.append(f"no key reports in 10 s windows starting {empty}")
        info.append(f"{len(keys)} key presses, conversions {conv[0][1] if conv else '?'}->"
                    f"{conv[-1][1] if conv else '?'} over {end:.0f} s")
        if app == "sp66":  # stage 5 = audio running; 10 ms scans, 750 blocks/s at 48 kHz
            st, sc, bl = after("@sp66_stage"), after("@sp66_scans") or 0, after("@sp66_blocks") or 0
            if st != 5 or after("@sp66_status") != 0:
                fails.append(f"sp66 stage={st} status={after('@sp66_status')} (want 5, 0)")
            if sc < 5000 or bl < 40000:
                fails.append(f"sp66 {sc} scans, {bl} audio blocks (want >= 5000, 40000)")
            info.append(f"sp66 {sc} scans, {bl} audio blocks")
        if app == "sp-1ll":  # 2 ms blocks: ~500 a second; no card in the model: song -1
            bl, st = after("@sp1ll_blocks") or 0, after("@sp1ll_status")
            if bl < 25000 or st != 0:
                fails.append(f"sp-1ll {bl} audio blocks, status {st} (want >= 25000, 0)")
            info.append(f"sp-1ll {bl} audio blocks, song {after('@sp1ll_song')}")
        if app == "wakes":  # 2 ms blocks (96 frames at 48 kHz): ~500 a second
            bl = after("@i2s_blocks") or 0
            if bl < 25000:
                fails.append(f"wakes {bl} I2S blocks (want >= 25000)")
            info.append(f"wakes {bl} I2S blocks")
    elif kind in ("e", "p", "g", "r", "s", "b"):
        if wdt:
            fails.append(f"WDT timeout at {wdt}")
        if kind == "b":
            t0 = float(re.search(r"@line (\d+\.\d+)", text).group(1))
            g2 = [(c, float(t)) for c, t in re.findall(r"GPREGRET2 <- 0x([0-9A-F]{2}) " + VT, text)
                  if float(t) > t0]
            if not g2 or g2[0][0] != "80" or g2[0][1] - t0 > 1.0:
                fails.append(f"no BOOT_SLOT 0 (GPREGRET2 <- 0x80) within 1 s of the line: {g2[:3]}")
            else:
                info.append(f"BOOT_SLOT 0 {g2[0][1] - t0:.3f} s after the line")
            if [t for t in launches if t > t0]:
                fails.append("launcher relaunched the app (no card: slot 0 can't install)")
            pc = after("@pc")
            if pc is None or pc >= 0x30000:
                fails.append(f"final PC {pc} not in the launcher")
        if kind == "g":
            g0 = float(re.search(r"@gated (\d+\.\d+)", text).group(1))
            g1 = float(re.search(r"@ungated (\d+\.\d+)", text).group(1))
            ex = [float(x) for x in re.findall(r"GPREGRET2 <- 0x5A " + VT, text)]
            if [t for t in ex if g0 <= t <= g1 + 0.5]:
                fails.append("exit while playing (gate open)")
        if kind == "s" and not re.search(r"Stalled=True " + VT, text):
            fails.append("the I2S stall was not set")
        if kind == "r":
            rel = float(re.search(r"@release (\d+\.\d+)", text).group(1))
            rs = [float(x) for x in re.findall(r"GPREGRET2 <- 0x00 " + VT, text)]
            rs = [t for t in rs if t > rel - 0.1]
            if not rs or rs[0] - rel > 0.5:
                fails.append(f"no restart (GPREGRET2 <- 0x00) within 0.5 s of the release: {rs[:3]}")
            elif not [t for t in launches if t > rs[0]]:
                fails.append("launcher did not relaunch the app after the restart")
            else:
                info.append(f"restart {rs[0] - rel:.3f} s after release, relaunched")
        elif kind in ("e", "g", "s"):
            rel = float(re.search(r"@release (\d+\.\d+)", text).group(1))
            ex = [float(x) for x in re.findall(r"GPREGRET2 <- 0x5A " + VT, text)]
            if not ex:
                fails.append("no exit (GPREGRET2 <- 0x5A)")
            else:
                info.append(f"exit {ex[0] - rel:.3f} s after release")
                if ex[0] - rel > 0.5:
                    fails.append("exit > 0.5 s after release (hook waited out its timeout?)")
            pc = after("@pc")
            if pc is None or pc >= 0x30000:
                fails.append(f"final PC {pc} not in the launcher")
        elif kind == "p" and not off:
            fails.append("no SYSTEM_OFF")
        elif kind == "p":
            info.append(f"SYSTEM_OFF at {off[0]:.3f} s")
    else:
        hold = kind in ("h", "hk")  # no stall: counted from Function down
        m = re.search(r"@fn (\d+\.\d+)" if hold else r"DropEnd=True " + VT, text)
        th = float(m.group(1)) if m else None
        limit = {"cfn": 14.0, "h": 36.5, "hk": 126.5}.get(kind, 8.0)
        least = {"h": 34.0, "hk": 124.0}.get(kind, 0.0)
        what = "Function down" if hold else "stall"
        dog = [t for r, t in resets if r & DOG and th is not None and t > th]
        if th is None or not wdt:
            fails.append("no WDT reset")
        else:
            dt = wdt[0] - th
            info.append(f"{what} at {th:.3f} s, WDT reset {dt:.3f} s later")
            if dt > limit:
                fails.append(f"WDT reset {dt:.3f} s after the {what} (> {limit} s)")
            if dt < least:
                fails.append(f"WDT reset {dt:.3f} s after the {what} (< {least} s)")
        if not dog:
            fails.append("no reset with RESETREAS.DOG")
        br = after("@boot_reason")
        if br is None or not br & DOG:
            fails.append(f"launcher boot_reason={br} (no DOG)")
        if len(wdt) > 1:
            fails.append(f"second WDT reset at {wdt[1:]}")
        if dog and [t for t in launches if t > dog[0]]:
            fails.append("launcher relaunched the app after the DOG reset")
        pc = after("@pc")
        if pc is None or pc >= 0x30000:
            fails.append(f"final PC {pc} not in the launcher")
        info.append(f"launcher boot_reason=0x{br or 0:x}, final PC 0x{pc or 0:x}")
    return fails, info


def after_line(lines, i):
    for v in lines[i + 1:i + 6]:
        m = re.fullmatch(r"\s*(0x[0-9A-Fa-f]+|\d+)\s*", v)
        if m:
            return int(m.group(1), 0)
    return None


def run_case(case, prefix):
    resc, log = os.path.join(OUT, case + ".resc"), os.path.join(OUT, case + ".log")
    open(resc, "w").write("\n".join(build(case, prefix).L) + "\n")
    with open(log, "w") as f:
        try:
            subprocess.run([RENODE, "--disable-gui", "--plain", "--console", "-e", f"include @{resc}"],
                           stdout=f, stderr=subprocess.STDOUT, timeout=900, start_new_session=True)
        except subprocess.TimeoutExpired:
            pass
    fails, info = check(case, log)
    return case, fails, info, log


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("prefix", nargs="?", default=os.path.join(WS, "build/gate"))
    ap.add_argument("-c", "--case", action="append",
                    help="default: a-midi a-launcher a-installer a-template a-engine a-sp66 "
                         "a-wakes a-emmcbench c-midi c-template c-engine c-sp66 c-wakes "
                         "c-emmcbench cfn-midi cfn-template cfn-sp66 cfn-wakes cfn-emmcbench "
                         "d-midi d-sp66 d-wakes d-emmcbench e-sp66 e-wakes e-emmcbench p-sp66 "
                         "p-wakes p-emmcbench a-sp-1ll c-sp-1ll cfn-sp-1ll d-sp-1ll e-sp-1ll "
                         "p-sp-1ll g-sp-1ll s-sp-1ll r-sp-1ll b-sp-1ll h-sp-1ll hk-sp-1ll e-installer "
                         "p-installer")
    ap.add_argument("-j", "--jobs", type=int, default=4)
    a = ap.parse_args()
    cases = a.case or ["a-midi", "a-launcher", "a-installer", "a-template", "a-engine", "a-sp66",
                       "a-wakes", "a-emmcbench", "c-midi", "c-template", "c-engine", "c-sp66",
                       "c-wakes", "c-emmcbench", "cfn-midi", "cfn-template", "cfn-sp66",
                       "cfn-wakes", "cfn-emmcbench", "d-midi", "d-sp66", "d-wakes", "d-emmcbench",
                       "e-sp66", "e-wakes", "e-emmcbench", "p-sp66", "p-wakes", "p-emmcbench",
                       "a-sp-1ll", "c-sp-1ll", "cfn-sp-1ll", "d-sp-1ll", "e-sp-1ll", "p-sp-1ll",
                       "g-sp-1ll", "s-sp-1ll", "r-sp-1ll", "b-sp-1ll", "h-sp-1ll", "hk-sp-1ll", "e-installer",
                       "p-installer"]
    prefix = os.path.abspath(a.prefix)
    os.makedirs(OUT, exist_ok=True)
    open(os.path.join(OUT, "ff.bin"), "wb").write(b"\xff" * 0x100000)
    open(os.path.join(OUT, "empty.bin"), "wb").write(b"\xff" * 0x1000)
    subprocess.run([sys.executable, os.path.join(REPO, "emu/mkstub.py"),
                    f"{prefix}-launcher/zephyr/zephyr.bin", os.path.join(OUT, "stub.bin")], check=True)
    bad = 0
    with ThreadPoolExecutor(a.jobs) as ex:
        for case, fails, info, log in ex.map(lambda c: run_case(c, prefix), cases):
            bad += bool(fails)
            print(f"{'FAIL' if fails else 'PASS'} {case}: {'; '.join(fails + info)}  [{log}]")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
