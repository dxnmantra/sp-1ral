# SPDX-License-Identifier: Apache-2.0
"""tools/web/assets/commands.json (the command registry) and tools/sprl_commands.py.

Structure and safety rules, GUI/CLI parity, the shared argument vectors, and argparse sync:
every example renders through to_argv and parses with the real sprl parsers (skipped when
the workspace tool's package is not importable). Nothing runs a command.
"""
import argparse
import contextlib
import copy
import io
import json
import os
import re
import sys
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
REPO = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)
sys.path.insert(0, os.path.join(REPO, "scripts", "sprl_cmds"))
import sprl_commands as sc  # noqa: E402

try:
    import commands  # scripts/sprl_cmds/commands.py; needs the workspace tool's package
except ImportError:
    commands = None

DOC = sc.load()
CMDS = {c["id"]: c for c in DOC["commands"]}
EXEMPT = DOC["parity_exempt"]
with open(os.path.join(REPO, "scripts", "sprl-commands.yml"), encoding="utf-8") as f:
    YML = dict(re.findall(r"- name: (\S+)\n\s+class: (\S+)", f.read()))
PENDING = {cid for cid, why in EXEMPT.items() if why.startswith("CLI twin pending")}


class Structure(unittest.TestCase):
    def test_registry_is_clean(self):
        self.assertEqual(sc.check(DOC), [])

    def test_lint_catches(self):
        def problems(cid, mutate):
            d = copy.deepcopy(DOC)
            mutate(next(c for c in d["commands"] if c["id"] == cid), d)
            return "\n".join(sc.check(d))
        self.assertIn("confirm.typed", problems("sprl.device.flash", lambda c, d: c["confirm"].pop("typed")))
        self.assertIn("confirm.warning", problems("sprl.device.flash", lambda c, d: c["confirm"].pop("warning")))
        self.assertIn("handoff", problems("sprl.device.flash", lambda c, d: c["run"]["browser"].update(handler="flash")))
        self.assertIn("confirm.text", problems("sprl.install", lambda c, d: c.pop("confirm")))
        self.assertIn("dry_run", problems("sprl.install", lambda c, d: c.pop("dry_run")))
        self.assertIn("raw bytes", problems("sprl.install", lambda c, d: c["args"]["properties"].update(
            load_addr={"type": "integer"})))
        self.assertIn("bad id", problems("sprl.new", lambda c, d: c.update(id="mod.x.new")))
        self.assertIn("not in contexts", problems("sprl.preview.press", lambda c, d: c.update(when=["nope"])))
        self.assertIn("agent_defaults", problems("sprl.new", lambda c, d: d["agent_defaults"].update(destructive="allow")))
        self.assertIn("unknown keywords", problems("sprl.new", lambda c, d: c["args"]["properties"]["name"].update(oneOf=[])))

    def test_agent_policy(self):
        self.assertEqual(DOC["agent_defaults"]["destructive"], "typed-approval")
        self.assertEqual(sc.agent_policy(CMDS["sprl.device.flash"], DOC), "typed-approval")
        self.assertEqual(sc.agent_policy(CMDS["sprl.install"], DOC), "approve")
        self.assertEqual(sc.agent_policy(CMDS["sprl.dump"], DOC), "deny")
        self.assertEqual(sc.agent_policy(CMDS["sprl.doctor"], DOC), "allow")
        # spike steps reset or power-cycle the spike but never write flash: read, no confirm
        self.assertEqual(CMDS["sprl.spike.step"]["effect"], "read")
        self.assertNotIn("confirm", CMDS["sprl.spike.step"])
        self.assertEqual(sc.agent_policy(CMDS["sprl.spike.step"], DOC), "allow")
        self.assertEqual(sc.agent_policy(CMDS["sprl.spike.selfwrite"], DOC), "approve")
        self.assertTrue(CMDS["sprl.spike.selfwrite"]["confirm"]["text"])

    def test_when(self):
        c = CMDS["sprl.spike.step"]
        self.assertTrue(sc.when_ok(c, {"spikeConnected": True}))
        self.assertFalse(sc.when_ok(c, {"spikeConnected": True, "busy": True}))
        self.assertFalse(sc.when_ok(c, {}))


class Parity(unittest.TestCase):
    def test_every_command_has_both_surfaces_or_an_exemption(self):
        for c in DOC["commands"]:
            run = c["run"]
            cli, gui = bool(run.get("cli", {}).get("cmd")), bool(run.get("browser") or run.get("host") is True)
            if c["id"] in EXEMPT:
                self.assertTrue(cli != gui, "%s: exempt but has both sides (drop the exemption)" % c["id"])
            else:
                self.assertTrue(cli and gui, c["id"])

    def test_exemptions_are_the_known_few(self):
        """Grows only by an owner call: every other command has a CLI and a studio route."""
        conn = "connection is implicit on the CLI (each sprl spike command opens and closes the port)"
        self.assertEqual(EXEMPT, {
            "sprl.spike.connect": conn, "sprl.spike.reconnect": conn, "sprl.spike.disconnect": conn,
            "sprl.studio": EXEMPT["sprl.studio"], "sprl.agent.call": EXEMPT["sprl.agent.call"]})
        self.assertEqual(PENDING, set())
        for cid in ("sprl.spike.connect", "sprl.spike.reconnect", "sprl.spike.disconnect"):
            self.assertEqual(sc.agent_policy(CMDS[cid], DOC), "deny")
            with self.assertRaises(ValueError):
                sc.to_argv(DOC, cid, {})
        d = copy.deepcopy(DOC)
        d["parity_exempt"].pop("sprl.spike.connect")
        self.assertIn("sprl.spike.connect: no run.cli and not parity_exempt", sc.check(d))

    def test_page_commands_have_cli_twins(self):
        self.assertEqual(sc.to_argv(DOC, "sprl.go.flash", {}), ["studio", "--page=flash"])
        self.assertEqual(sc.to_argv(DOC, "sprl.spike.copy-log", {}), ["spike", "log"])
        self.assertEqual(sc.to_argv(DOC, "sprl.preview.fader", {"fader": 2, "value": 0.25}), ["sim", "fader", "2", "0.25"])
        self.assertEqual(sc.to_argv(DOC, "sprl.preview.press", {"key": "fn", "up": True}), ["sim", "press", "fn", "--up"])
        self.assertEqual(sc.to_argv(DOC, "sprl.spike.step", {"step": "5.2"}, yes=True), ["spike", "step", "5.2"])
        self.assertEqual(sc.to_argv(DOC, "sprl.spike.selfwrite", {}, yes=True), ["spike", "selfwrite", "--yes"])
        self.assertEqual(sc.to_argv(DOC, "sprl.spike.selfwrite", {}), ["spike", "selfwrite"])
        self.assertEqual(sc.to_argv(DOC, "sprl.editors.export", {"kind": "led", "file": "d.json"}), ["export", "led", "d.json"])
        self.assertEqual(sc.to_argv(DOC, "sprl.studio", {"page": "led"}), ["studio", "--page=led"])
        go = [c for c in DOC["commands"] if c["id"].startswith("sprl.go.")]
        self.assertEqual(len(go), 10)
        self.assertEqual(sc.to_argv(DOC, "sprl.go.agent", {}), ["studio", "--page=agent"])
        for c in go:
            self.assertEqual(c["run"]["cli"]["cmd"], ["studio", "--page=" + c["id"][len("sprl.go."):]])
            self.assertEqual((c["effect"], sc.agent_policy(c, DOC)), ("read", "deny"))

    def test_a_missing_side_fails(self):
        d = copy.deepcopy(DOC)
        next(c for c in d["commands"] if c["id"] == "sprl.doctor")["run"].pop("host")
        self.assertTrue(any("no GUI route" in p for p in sc.check(d)))
        d = copy.deepcopy(DOC)
        next(c for c in d["commands"] if c["id"] == "sprl.doctor")["run"].pop("cli")
        self.assertTrue(any("no run.cli" in p for p in sc.check(d)))

    def test_yml_and_registry_agree(self):
        clis = [c for c in DOC["commands"] if c["run"].get("cli")]
        heads = {c["run"]["cli"]["cmd"][0] for c in clis}
        self.assertEqual(set(YML) - heads, set(), "yml commands without a registry entry")
        for c in clis:
            head = c["run"]["cli"]["cmd"][0]
            if c["id"] in PENDING:
                self.assertNotIn(head, YML, "%s: CLI exists now, drop the exemption" % c["id"])
            else:
                self.assertIn(head, YML, c["id"])


class Argv(unittest.TestCase):
    def test_destructive_refused(self):
        for cid, c in CMDS.items():
            if c["effect"] == "destructive":
                for yes in (False, True):
                    with self.assertRaises(PermissionError):
                        sc.to_argv(DOC, cid, c["examples"][0]["args"], yes=yes)
        # flash has a CLI twin now, but the registry still never renders it: the human types ERASE
        self.assertEqual(CMDS["sprl.device.flash"]["run"]["cli"]["cmd"], ["te-flash"])
        with self.assertRaises(PermissionError):
            sc.to_argv(DOC, "sprl.device.flash", {"bin": "build/launcher/zephyr/zephyr.bin"}, yes=True)

    def test_yes_only_when_asked_and_only_for_device(self):
        self.assertEqual(sc.to_argv(DOC, "sprl.install", {"target": "a", "slot": 3}), ["install", "a", "--slot=3"])
        self.assertEqual(sc.to_argv(DOC, "sprl.install", {"target": "a"}, yes=True), ["install", "a", "--yes"])
        self.assertEqual(sc.to_argv(DOC, "sprl.mod.check", {"mod": "m"}, yes=True), ["mod", "check", "m"])

    def test_render(self):
        self.assertEqual(sc.to_argv(DOC, "sprl.run", {"app": "x", "headless": True, "http_port": 1}),
                         ["run", "x", "--headless", "--http-port=1"])
        self.assertEqual(sc.to_argv(DOC, "sprl.test.run", {"trace": ["a", "b"]}), ["test", "run", "a", "b"])
        with self.assertRaises(ValueError):
            sc.to_argv(DOC, "sprl.install", {"target": "a", "slot": 32})

    def test_vectors(self):
        with open(os.path.join(TOOLS, "web", "assets", "palette", "arg-vectors.json"), encoding="utf-8") as f:
            vectors = json.load(f)
        for v in vectors:
            if v["ok"]:
                self.assertEqual(sc.validate(v["schema"], v["input"]), v["value"], v)
            else:
                with self.assertRaises(ValueError) as e:
                    sc.validate(v["schema"], v["input"])
                self.assertEqual(str(e.exception), v["error"], v)


class Main(unittest.TestCase):
    def run_main(self, *argv):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = sc.main(list(argv))
        return rc, out.getvalue()

    def test_list_json_is_the_document(self):
        rc, out = self.run_main("list", "--json")
        self.assertEqual(rc, 0)
        self.assertEqual(json.loads(out), DOC)

    def test_show_and_docs(self):
        rc, out = self.run_main("show", "sprl.install")
        self.assertEqual((rc, json.loads(out)["id"]), (0, "sprl.install"))
        rc, out = self.run_main("docs")
        self.assertEqual(rc, 0)
        for cid in CMDS:
            self.assertIn("### %s: " % cid, out)
        for line in ("\nsprl spike step 2.1\n", "\nsprl spike selfwrite\n", "\nsprl sim fader 1 0.5\n",
                     "\nsprl sim press play --up\n", "\nsprl export led design.json\n", "\nsprl studio --page=flash\n",
                     "\nsprl te-flash build/launcher/zephyr/zephyr.bin\n", "\n## sprl te-flash\n",
                     "Studio: none: the agent server's one-shot client", "connection is implicit on the CLI"):
            self.assertIn(line, out)
        self.assertNotIn("(pending)", out)


class _Parsed(Exception):
    pass


@unittest.skipUnless(commands, "workspace tool package not importable")
class ArgparseSync(unittest.TestCase):
    """Each example, rendered by to_argv, parses with the real parser; nothing runs."""

    def parse(self, argv):
        cls = getattr(commands, YML[argv[0]])
        inst = cls()
        if isinstance(inst, commands._Forward):
            real = argparse.ArgumentParser.parse_args

            def sentinel(p, args=None, namespace=None):
                raise _Parsed(real(p, args, namespace))
            fwd = inst.argv(argparse.Namespace(rest=argv[1:]), [])
            with mock.patch.object(argparse.ArgumentParser, "parse_args", sentinel), \
                    mock.patch.dict(os.environ, {"SPRL_SIM_DIR": ""}):
                with self.assertRaises(_Parsed):
                    commands._tool(inst.TOOL).main(fwd)
            return
        ap = argparse.ArgumentParser()
        inst.do_add_parser(ap.add_subparsers(dest="command"))
        ap.parse_args(argv)

    def test_examples_parse(self):
        for cid, c in CMDS.items():
            if cid in PENDING or c["effect"] == "destructive" or not c["run"].get("cli"):
                continue
            for ex in c["examples"]:
                argv = sc.to_argv(DOC, cid, ex["args"], yes=True)
                with self.subTest(cid=cid, argv=argv):
                    try:
                        self.parse(argv)
                    except SystemExit as e:
                        self.fail("%s: argparse refused %s (exit %s)" % (cid, argv, e.code))


if __name__ == "__main__":
    unittest.main()
