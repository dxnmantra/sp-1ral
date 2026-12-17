# SPDX-License-Identifier: Apache-2.0
"""sprl extension commands. Declared in scripts/sprl-commands.yml.

Thin wrappers: the host logic lives in tools/ (sprl_sim.py, sprl_pack.py, sprl_install.py,
sprl_debug.py, sprl_mod.py, sprl_spike.py, te_flash.py) so it is testable without the workspace
tool. Nothing here touches a device except `install --yes`, `spike step` (the spike's test shell; some steps
reset it), `spike selfwrite --yes` and `te-flash --confirm ERASE`.
"""
import argparse
import contextlib
import io
import os
import re
import shutil
import subprocess
import sys

from west.commands import CommandError, WestCommand

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOLS = os.path.join(REPO, "tools")
SIM_BOARD = ["-b", "native_sim/native/64", "-S", "sp1-sim"]


def _tool(name):
    """Import tools/<name>.py lazily; None if this checkout does not have it."""
    if TOOLS not in sys.path:
        sys.path.insert(0, TOOLS)
    try:
        return __import__(name)
    except ModuleNotFoundError as e:
        if e.name != name:
            raise
        return None


_REF = {}


def reference(name):
    """The command's section of docs/CLI.md (tools/sprl_commands.py sections()), so `sprl help
    NAME` and `--help` say what the reference says. None if the registry can't be read."""
    if not _REF:
        try:
            sc = _tool("sprl_commands")
            _REF.update(sc.sections(sc.load()))
        except Exception:  # noqa: BLE001 (help falls back to the docstring; `sprl commands` reports why)
            _REF[None] = None
    return _REF.get(name)


def _done(rc):
    if rc:
        raise CommandError(returncode=rc)


def _app_name(app_dir):
    return os.path.basename(os.path.abspath(app_dir).rstrip(os.sep))


class _Cmd(WestCommand):
    NAME = HELP = ""

    def __init__(self):
        super().__init__(self.NAME, self.HELP, self.__doc__ or self.HELP)

    def do_add_parser(self, parser_adder):
        p = parser_adder.add_parser(self.name, help=self.help, prog="sprl " + self.name,
                                    description=reference(self.name) or self.description,
                                    formatter_class=argparse.RawDescriptionHelpFormatter)
        self.args(p)
        return p

    def args(self, p):
        pass

    def build(self, app_dir, board_args, build_dir):
        cmd = [sys.executable, "-m", "west", "build", "-p", "auto", *board_args, "-d", build_dir, app_dir]
        self.inf("building: " + " ".join(cmd[2:]))
        _done(subprocess.run(cmd, cwd=self.topdir).returncode)

    def sim_exe(self, app_dir):
        d = os.path.join(self.topdir, "build", _app_name(app_dir) + "-sim")
        self.build(os.path.abspath(app_dir), SIM_BOARD, d)
        return os.path.join(d, "zephyr", "zephyr.exe")


class New(_Cmd):
    """Create an app from apps/template (whatever the template holds today).

    sprl new my_app            -> sp-1ral/apps/my_app
    sprl new my_app --dir DIR  -> DIR/my_app
    """
    NAME, HELP = "new", "create an app from the template"

    def args(self, p):
        p.add_argument("name", help="app name: a-z, 0-9, _ (max 31 chars; the .sprl header holds 32)")
        p.add_argument("--dir", default=os.path.join(REPO, "apps"), help="parent dir (default: apps/)")

    def do_run(self, args, unknown):
        _done(new_app(args.name, args.dir, self.inf, self.err))


NAME_RE = r"[a-z][a-z0-9_]{0,30}"   # app names: no path parts; the .sprl name field is 32 B


def trace_exe(topdir, app):
    """build/<app>-sim/zephyr/zephyr.exe for a trace's "app"; ValueError unless a plain name."""
    if not isinstance(app, str) or not re.fullmatch(NAME_RE, app):
        raise ValueError("trace app %r is not an app name (%s)" % (app, NAME_RE))
    return os.path.join(topdir, "build", app + "-sim", "zephyr", "zephyr.exe")


def debug_argv(cmd, argv, environ=os.environ):
    """`log` without --port/--pty: add --pty of the sim running in $SPRL_SIM_DIR, if any.
    No $SPRL_SIM_DIR, a dead or foreign pid: nothing added (never ./run.json)."""
    sim_dir = environ.get("SPRL_SIM_DIR")
    if cmd == "log" and sim_dir and not {"--port", "--pty"} & set(argv):
        pty = _tool("sprl_sim").live_pty(sim_dir)
        if pty:
            return argv + ["--pty", pty]
    return argv


def new_app(name, parent, out=print, err=print):
    if not re.fullmatch(NAME_RE, name):
        err("bad name %r: use a-z, 0-9, _ and start with a letter (max 31)" % name)
        return 2
    dst = os.path.join(parent, name)
    if os.path.exists(dst):
        err("%s already exists" % dst)
        return 2
    shutil.copytree(os.path.join(REPO, "apps", "template"), dst,
                    ignore=shutil.ignore_patterns("build*", "__pycache__", "sprl-sim"))
    for f, old, new in (("CMakeLists.txt", "project(sprl_template)", "project(%s)" % name),
                        ("README.md", "# template\n", "# %s\n" % name)):
        p = os.path.join(dst, f)
        if os.path.exists(p):
            with open(p) as fh:
                s = fh.read()
            with open(p, "w") as fh:
                fh.write(s.replace(old, new, 1))
    out("created %s\n  sprl run %s          # virtual SP-1 (sim)\n"
        "  sprl build -b sp1 -d build/%s %s" % (dst, dst, name, dst))
    return 0


class Run(_Cmd):
    """Build an app for the virtual SP-1 (native_sim/native/64 -S sp1-sim) and run it.

    Writes $SPRL_SIM_DIR/run.json {"pid","pty","sock","http"} (default sim dir:
    build/<app>-sim/sprl-sim) and serves the preview on 127.0.0.1 only. It prints the URL and
    never opens a browser. Ctrl-C stops the sim. A model, not hardware.
    --record T.sprltrace: on stop, write the live session (boot to stop: the keys and faders
    sent, the LEDs and exit seen) as a trace for `sprl test run`.
    """
    NAME, HELP = "run", "run an app on the virtual SP-1 with a browser preview"

    def args(self, p):
        p.add_argument("app", nargs="?", default=".", help="app dir (default: .)")
        p.add_argument("--headless", action="store_true", help="also print bridge lines to stdout")
        p.add_argument("--http-port", type=int, default=8765)
        p.add_argument("--exe", help="skip the build, run this zephyr.exe")
        p.add_argument("--record", help="on stop, write the live session as a .sprltrace")

    def do_run(self, args, unknown):
        exe = args.exe or self.sim_exe(args.app)
        sim_dir = os.environ.get("SPRL_SIM_DIR") or os.path.join(os.path.dirname(os.path.dirname(exe)), "sprl-sim")
        _done(_tool("sprl_sim").serve(exe, sim_dir, args.http_port, args.headless, record=args.record))


class Web(_Cmd):
    """Serve tools/web on 127.0.0.1 (no sim): the device page flashes through the TE bootloader
    and runs the spike's day-1 tests over Web Serial. Prints the URL; never opens a browser.
    Ctrl-C stops it.
    """
    NAME, HELP = "web", "serve the device page (flash + spike tests) on 127.0.0.1"

    def args(self, p):
        p.add_argument("--http-port", type=int, default=8766)

    def do_run(self, args, unknown):
        _done(web(args.http_port))


def web(http_port, out=print):
    srv = _tool("sprl_sim").web(http_port)
    out("device page: http://127.0.0.1:%d/device/  (open it yourself in a Chromium browser; Ctrl-C stops)"
        % srv.server_address[1])
    sys.stdout.flush()
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()
    return 0


DESKTOP = os.path.join(TOOLS, "desktop")


class Studio(_Cmd):
    """Open tools/web (device, editors, catalog, preview) in the desktop shell, tools/desktop:
    Web Serial without a browser. Needs node and a one-time
    `npm install` in tools/desktop; prints how if it is missing.
    """
    NAME, HELP = "studio", "open the desktop shell (device page, editors, catalog)"

    def args(self, p):
        p.add_argument("--page", choices=STUDIO_PAGES, help="open this page (default: device); "
                       "the palette's Go to ... commands")
        p.add_argument("--potato", choices=POTATO_MODES, help="posters instead of the fly-to clips: on, off or "
                       "auto (the default: on for weak machines); the studio remembers it")

    def do_run(self, args, unknown):
        _done(studio(page=args.page, potato=args.potato))


# The palette's sprl.go.<page> commands; tools/desktop/lib.js PAGES maps them to URLs.
STUDIO_PAGES = ("device", "flash", "spike", "editors", "led", "input", "manifest", "catalog", "preview", "agent")
# The palette's sprl.studio.potato modes; tools/desktop/lib.js startUrl passes one as ?potato=.
POTATO_MODES = ("auto", "on", "off")


def studio(desktop=DESKTOP, run=subprocess.call, out=print, page=None, potato=None):
    if not os.path.isdir(os.path.join(desktop, "node_modules", "electron")):
        out("tools/desktop has no node_modules. Install once (needs node + npm):\n"
            "  cd %s && npm install" % desktop)
        return 1
    return run(["npx", "--no-install", "electron", desktop] + (["--page=" + page] if page else [])
               + (["--potato=" + potato] if potato else []), cwd=desktop)


class Install(_Cmd):
    """Pack an app (or take a .sprl) and install it into a library slot over USB.

    DRY RUN unless --yes: prints what would be written and touches no device.
    With --yes it runs tools/sprl_install.py push. Only launcher images (linked at 0x30000)
    are accepted; standalone (0x20000) images are refused.
    """
    NAME, HELP = "install", "install an app into the library (dry run unless --yes)"

    def args(self, p):
        p.add_argument("target", help="app dir or .sprl file")
        p.add_argument("--yes", action="store_true", help="really write to the device")
        p.add_argument("--yes-untested", action="store_true",
                       help="also an image not in tools/web/assets/verified.json (not run on hardware)")
        p.add_argument("--slot", type=int, default=1, choices=range(64), metavar="0..63")
        p.add_argument("--port", help="serial device (default: find the installer by USB id)")
        p.add_argument("--version", default="0.1")
        p.add_argument("--icon", default="0b00010001", help="LED icon bitmask (sprl_pack.py)")

    def do_run(self, args, unknown):
        sprl = args.target
        if not sprl.endswith(".sprl"):
            name = _app_name(sprl)
            d = os.path.join(self.topdir, "build", name)
            self.build(os.path.abspath(sprl), ["-b", "sp1"], d)
            sprl = os.path.join(d, name + ".sprl")
            _done(_tool("sprl_pack").main(["pack", os.path.join(d, "zephyr", "zephyr.bin"), "-o", sprl,
                                           "--name", name, "--version", args.version, "--icon", args.icon]))
        _done(install(sprl, args.slot, args.yes, args.port, untested=args.yes_untested))


def install(sprl, slot, yes, port=None, out=print, untested=False):
    pack = _tool("sprl_pack")
    try:   # parse() refuses anything not linked at 0x30000 (standalone images) or untagged
        with open(sprl, "rb") as f:
            h = pack.parse(f.read())
    except (OSError, pack.SprlError) as e:
        out("error: %s" % e)
        return 1
    what = "%s (%s %s, %d B image) -> library slot %d" % (sprl, h["name"], h["version"], h["size"], slot)
    if not yes:
        out("dry run: would write %s, replacing whatever that slot holds.\n"
            "Nothing was sent to any device. Rerun with --yes to install." % what)
        return 0
    out("installing %s" % what)
    return _tool("sprl_install").main((["--port", port] if port else []) + ["push", "--slot", str(slot), sprl]
                                      + (["--yes-untested"] if untested else []))


class _Forward(_Cmd):
    """Forward to tools/<TOOL>.py main(argv)."""
    TOOL = WHAT = ""

    def __init__(self):
        WestCommand.__init__(self, self.NAME, self.HELP, self.HELP, accepts_unknown_args=True)

    def args(self, p):
        p.add_argument("rest", nargs=argparse.REMAINDER, help="passed to tools/%s.py" % self.TOOL)

    def argv(self, args, unknown):
        return [self.NAME] + args.rest + unknown

    def do_run(self, args, unknown):
        mod = _tool(self.TOOL)
        if mod is None:
            self.err("tools/%s.py is not in this checkout (%s); nothing to run" % (self.TOOL, self.WHAT))
            _done(2)
        _done(mod.main(self.argv(args, unknown)))


class _Debug(_Forward):
    TOOL, WHAT = "sprl_debug", "the debug kit"

    def argv(self, args, unknown):
        argv = super().argv(args, unknown)
        return [argv[0]] + debug_argv(self.NAME, argv[1:])


class Log(_Debug):
    NAME, HELP = "log", "show an app's log (USB CDC, or the running sim's pty)"


class Dump(_Debug):
    NAME, HELP = "dump", "read and decode a crash dump"


class Doctor(_Debug):
    NAME, HELP = "doctor", "check the device, port and permissions"


class Stats(_Debug):
    NAME, HELP = "stats", "show runtime stats from the debug kit"


class Mod(_Forward):
    NAME, HELP, TOOL, WHAT = "mod", "pack or check a .sprlmod (mod pack|check ...)", "sprl_mod", "the mod tools"

    def argv(self, args, unknown):
        return args.rest + unknown


class Commands(_Forward):
    """`sprl commands list [--json]` / `show ID` / `docs`: the command registry
    (tools/web/assets/commands.json), validated first. `docs` prints docs/CLI.md."""
    NAME, HELP = "commands", "list the command registry (commands list|show|docs)"
    TOOL, WHAT = "sprl_commands", "the command registry"

    def argv(self, args, unknown):
        return args.rest + unknown


class Agent(_Forward):
    """`sprl agent mcp` / `call TOOL ['{json}']...` / `approve` / `status`. Register agent hosts
    with `python tools/sprl_agent.py mcp` directly, so nothing else can write to the stdio stream."""
    NAME, HELP = "agent", "agent (MCP) server, approver and one-shot client (agent mcp|call|approve|status ...)"
    TOOL, WHAT = "sprl_agent", "the agent server"

    def argv(self, args, unknown):
        return args.rest + unknown


class Spike(_Forward):
    """`sprl spike step STEP` / `selfwrite [--yes]` / `log`: the device page's spike day-1 tests
    over the spike's own USB serial (1209:0005). See tools/sprl_spike.py --help."""
    NAME, HELP = "spike", "run the spike's day-1 test steps over USB serial (spike step|selfwrite|log ...)"
    TOOL, WHAT = "sprl_spike", "the spike runner"

    def argv(self, args, unknown):
        return args.rest + unknown


class Sim(_Forward):
    """`sprl sim press KEY [--up]` / `sim fader N V`: the preview's keys and faders on the sim
    that `sprl run` started (found by its run.json). See tools/sprl_sim.py --help."""
    NAME, HELP = "sim", "press keys or move faders on the running sim (sim press|fader ...)"
    TOOL, WHAT = "sprl_sim", "the sim host"

    def argv(self, args, unknown):
        return args.rest + unknown


EXPORT_MJS = os.path.join(TOOLS, "web", "editors", "export.mjs")


class Export(_Cmd):
    """The editors' Export button, headless: tools/web/editors/export.mjs (same code) turns the
    JSON an editor's Save button writes into the mod file, on stdout.

    sprl export led design.json > mymod/leds.lua
    sprl export input < map.json > mymod/inputs.lua
    sprl export manifest draft.json > mymod/manifest.json
    """
    NAME, HELP = "export", "export leds.lua, inputs.lua or manifest.json from a saved editor design"

    def args(self, p):
        p.add_argument("kind", choices=("led", "input", "manifest"), help="which editor")
        p.add_argument("file", nargs="?", help="the saved editor JSON (default: stdin)")

    def do_run(self, args, unknown):
        _done(export(args.kind, args.file))


def export(kind, file=None, run=subprocess.call, out=print):
    if not shutil.which("node"):
        out("sprl export needs node on PATH")
        return 2
    return run(["node", EXPORT_MJS, kind, file or "/dev/stdin"])


class Flash(_Cmd):
    """Flash a 0x20000 image (the launcher, a standalone app or a bundle) through the TE
    bootloader with tools/te_flash.py and all of its checks.

    Flashing REPLACES THE STOCK TE FIRMWARE FOR GOOD. A dry run unless you type the word:
      sprl te-flash build/launcher/zephyr/zephyr.bin                  checks + dry run, no device
      sprl te-flash build/launcher/zephyr/zephyr.bin --confirm ERASE  flash for real
      sprl te-flash build/launcher/zephyr/zephyr.bin --confirm        asks you to type ERASE
    Enter the bootloader first: device off, hold Track 1 + Track 4, plug in USB-C.
    Named te-flash so it does not shadow the workspace tool's built-in `flash`.
    """
    NAME, HELP = "te-flash", "flash a 0x20000 image via the TE bootloader (dry run unless --confirm ERASE)"

    def args(self, p):
        p.add_argument("bin", help="zephyr.bin linked at 0x20000, inside its build dir")
        p.add_argument("--port", help="serial device (default: find the bootloader, 2367:1701)")
        p.add_argument("--link-addr", help="only when no zephyr/.config sits beside the .bin")
        p.add_argument("--confirm", nargs="?", const="", metavar="WORD",
                       help="the confirmation word, ERASE, to flash for real; without WORD you are asked")

    def do_run(self, args, unknown):
        _done(flash(args.bin, args.confirm, args.port, args.link_addr))


def flash(bin_path, confirm=None, port=None, link_addr=None, out=print, ask=input):
    """confirm None: te_flash dry run. "": ask for the word. Anything but the exact word: refused."""
    sc = _tool("sprl_commands")
    conf = sc.command(sc.load(), "sprl.device.flash")["confirm"]
    word, te = conf["typed"], _tool("te_flash")
    extra = ["--link-addr", link_addr] if link_addr else []
    out("WARNING: " + conf["warning"])
    if confirm is None:
        with contextlib.redirect_stdout(io.StringIO()):   # the packet dump; the summary goes to stderr
            rc = te.main([bin_path, "--dry-run"] + extra)
        if rc == 0:
            out("dry run only: nothing was sent to any device. To flash for real:\n"
                "  sprl te-flash %s --confirm %s" % (bin_path, word))
        return rc
    if confirm == "":
        try:
            confirm = ask("Type %s to erase the stock TE firmware and flash %s: " % (word, bin_path))
        except EOFError:
            confirm = ""
    if confirm != word:
        out("not flashed: the confirmation word is %s, typed exactly. Nothing was sent." % word)
        return 1
    return te.main([bin_path, "--yes"] + (["--port", port] if port else []) + extra)


class Test(_Cmd):
    """Recorded traces (.sprltrace, tests/sim/traces/README.md) on the virtual SP-1.

    sprl test record APP -o T.sprltrace [--inputs IN.jsonl] [--ms N]
    sprl test run T.sprltrace... [--exe EXE]   (exit 1 on mismatch)
    """
    NAME, HELP = "test", "record or replay .sprltrace files on the sim"

    def args(self, p):
        sub = p.add_subparsers(dest="sub", required=True)
        r = sub.add_parser("record")
        r.add_argument("app")
        r.add_argument("-o", "--output", required=True)
        r.add_argument("--inputs")
        r.add_argument("--ms", type=int, default=3000)
        r.add_argument("--exe", help="skip the build, use this zephyr.exe")
        t = sub.add_parser("run")
        t.add_argument("trace", nargs="+")
        t.add_argument("--exe", help="default: build/<app in the trace>-sim/zephyr/zephyr.exe")

    def do_run(self, args, unknown):
        sim = _tool("sprl_sim")
        if args.sub == "record":
            exe = args.exe or self.sim_exe(args.app)
            argv = ["record", exe, "-o", args.output, "--ms", str(args.ms), "--app", _app_name(args.app)]
            _done(sim.main(argv + (["--inputs", args.inputs] if args.inputs else [])))
            return
        rc = 0
        for t in args.trace:
            try:
                exe = args.exe or trace_exe(self.topdir, sim.load(t)[0].get("app"))
            except (OSError, ValueError) as e:
                self.err("%s: %s" % (t, e))
                rc = 2
                continue
            if not os.path.exists(exe):
                self.err("%s: no %s; build it with `sprl run <app>` or pass --exe" % (t, exe))
                rc = 2
                continue
            rc = max(rc, sim.main(["replay", t, "--exe", exe]))
        _done(rc)
