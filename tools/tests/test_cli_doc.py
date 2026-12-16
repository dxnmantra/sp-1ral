# SPDX-License-Identifier: Apache-2.0
"""docs/CLI.md is what `sprl commands docs` prints (regenerate: python3 tools/sprl_commands.py docs
> docs/CLI.md). Every sprl command in scripts/sprl-commands.yml has its section and an exit-code
list, and `sprl help CMD` / `--help` prints that same section (with the real parsers; skipped
when the workspace tool's package is not importable)."""
import argparse
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tools"))
sys.path.insert(0, os.path.join(REPO, "scripts", "sprl_cmds"))
import sprl_commands as sc  # noqa: E402

try:
    import commands  # needs the workspace tool's package
except ImportError:
    commands = None

DOC = sc.load()


def cli_md():
    with open(os.path.join(REPO, "docs", "CLI.md"), encoding="utf-8") as f:
        return f.read()


class CliDoc(unittest.TestCase):
    def test_up_to_date(self):
        self.assertEqual(cli_md(), sc.docs(DOC),
                         "docs/CLI.md is stale: python3 tools/sprl_commands.py docs > docs/CLI.md")

    def test_every_command_has_a_section_with_exit_codes(self):
        md, sec = cli_md(), sc.sections(DOC)
        for name, _ in sc.yml_commands():
            with self.subTest(name=name):
                self.assertIn("\n## sprl %s\n\n%s" % (name, sec[name]), md)
                self.assertIn("- Exit codes: ", sec[name])
        for c in DOC["commands"]:
            self.assertIn("\n### %s: " % c["id"], md)
        self.assertEqual(len(sc.yml_commands()), 17)

    def test_every_agent_tool_and_subcommand_is_listed(self):
        import sprl_agent
        sec = sc.sections(DOC)["agent"]
        for c in sprl_agent.exposed(DOC):
            self.assertIn("| `%s` |" % c["id"], sec)
        for sub in ("mcp", "call", "approve", "status"):
            self.assertIn("`sprl agent %s`: " % sub, sec)
        for flag in ("--allow", "--target", "--root", "--http-port", "--no-http", "--open-url"):
            self.assertIn("| `%s` |" % flag, sec)

    def test_denied_commands_say_why(self):
        for c in DOC["commands"]:
            if c.get("agent") == "deny" and c["id"] not in sc._agent_mod().EXCLUDED:   # EXCLUDED gives its own
                self.assertIn("not exposed to agents: " + c["agent_why"], "\n".join(sc.entry(DOC, c, sc._agent_mod())))


@unittest.skipUnless(commands, "workspace tool package not importable")
class HelpMatches(unittest.TestCase):
    def test_help_is_the_section(self):
        sec = sc.sections(DOC)
        for name, cls in commands_by_name().items():
            with self.subTest(name=name):
                ap = argparse.ArgumentParser()
                p = cls().do_add_parser(ap.add_subparsers())
                self.assertEqual(p.description, sec[name])
                self.assertIn(sec[name].rstrip(), p.format_help())


def commands_by_name():
    import re
    with open(sc.YML, encoding="utf-8") as f:
        return {n: getattr(commands, k) for n, k in re.findall(r"- name: (\S+)\n\s+class: (\S+)", f.read())}


if __name__ == "__main__":
    unittest.main()
