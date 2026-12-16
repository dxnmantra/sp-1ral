# SPDX-License-Identifier: Apache-2.0
"""The command registry, tools/web/assets/commands.json: one file read by the CLI, the
browser palette (assets/palette/registry.mjs) and headless hosts.

  sprl commands list [--json]   validated registry (JSON: the whole document)
  sprl commands show ID         one command as JSON
  sprl commands docs            docs/CLI.md, the CLI reference, on stdout

Library: load(), check(doc), validate(schema, args), to_argv(id, args, yes=False),
agent_policy(cmd, doc), when_ok(cmd, ctx). Nothing here runs a command; to_argv only
renders argv for `sprl`, and refuses the destructive class outright.
"""
import argparse
import ast
import inspect
import json
import os
import re
import shlex
import sys

PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "web", "assets", "commands.json")
SCHEMA_MAJOR = 1
ID_RE = r"[a-z][a-z0-9]*(\.[a-z][a-z0-9-]*)+"
EFFECTS = ("read", "local", "device", "destructive")
AGENT_DEFAULTS = {"read": "allow", "local": "allow", "device": "approve", "destructive": "typed-approval"}
CATEGORIES = {"Navigate", "Device", "Spike", "Editors", "Preview", "App", "Mods", "Debug", "Test", "Meta"}
TYPES = {"string", "integer", "number", "boolean", "array"}
ARG_KEYS = {"type", "enum", "minimum", "maximum", "pattern", "minLength", "maxLength", "items", "default",
            "description", "format", "x-sprl-path"}
FORMATS = {"path", "file", "port"}
PATH_KINDS = {"sprl", "bin", "sprlmod", "app_dir", "trace", "exe", "design"}
# No argument may be a flash address, a register or raw bytes.
BANNED_ARG = re.compile(r"(^|_)(addr|address|register|reg|bytes|raw|offset|hex|gpregret)($|_)")
CANCEL = {"safe-boundary", "immediate", "none"}
TARGETS = {"usb", "sim", "dry-run"}
DRY_RUN = {"default", "supported", "none"}


class RegistryError(ValueError):
    pass


def load(path=PATH):
    with open(path, encoding="utf-8") as f:
        doc = json.load(f)
    if not isinstance(doc, dict) or doc.get("schema_version") != SCHEMA_MAJOR:
        raise RegistryError("%s: schema_version %r, want %d" % (path, doc.get("schema_version"), SCHEMA_MAJOR))
    return doc


def command(doc, cid):
    for c in doc["commands"]:
        if c["id"] == cid:
            return c
    raise KeyError(cid)


# ---- argument validation (same subset and messages as registry.mjs; arg-vectors.json pins both) ----

def _is_int(v):
    return (isinstance(v, int) and not isinstance(v, bool)) or (isinstance(v, float) and v.is_integer())


def _one(name, s, v):
    t = s.get("type")
    if t == "array":
        if not isinstance(v, list):
            return None, "%s: want array" % name
        out = []
        for i, x in enumerate(v):
            x, err = _one("%s[%d]" % (name, i), s.get("items", {}), x)
            if err:
                return None, err
            out.append(x)
        return out, None
    if t == "string" and not isinstance(v, str):
        return None, "%s: want string" % name
    if t == "integer":
        if not _is_int(v):
            return None, "%s: want integer" % name
        v = int(v)
    if t == "number" and (isinstance(v, bool) or not isinstance(v, (int, float))):
        return None, "%s: want number" % name
    if t == "boolean" and not isinstance(v, bool):
        return None, "%s: want boolean" % name
    if "enum" in s and v not in s["enum"]:
        return None, "%s: not an allowed value" % name
    if "minimum" in s and v < s["minimum"]:
        return None, "%s: below %s" % (name, _num(s["minimum"]))
    if "maximum" in s and v > s["maximum"]:
        return None, "%s: above %s" % (name, _num(s["maximum"]))
    if "minLength" in s and len(v) < s["minLength"]:
        return None, "%s: too short" % name
    if "maxLength" in s and len(v) > s["maxLength"]:
        return None, "%s: too long" % name
    if "pattern" in s and not re.search(s["pattern"], v):
        return None, "%s: does not match %s" % (name, s["pattern"])
    return v, None


def _num(x):
    return str(int(x)) if _is_int(x) else repr(x)


def validate(schema, args):
    """args with defaults filled in; ValueError with one message on the first problem."""
    if not isinstance(args, dict):
        raise ValueError("args: want an object")
    props = schema.get("properties", {})
    out = {}
    for k in args:
        if k not in props:
            raise ValueError("%s: unknown argument" % k)
    for k, s in props.items():
        if k in args:
            out[k], err = _one(k, s, args[k])
            if err:
                raise ValueError(err)
        elif k in schema.get("required", []):
            raise ValueError("%s: required" % k)
        elif "default" in s:
            out[k] = s["default"]
    return out


def to_argv(doc, cid, args, yes=False):
    """`sprl` argv for a command (without "sprl"). Only args the caller gave are rendered;
    `yes` adds run.cli.yes for device commands only. Destructive: PermissionError, always."""
    c = command(doc, cid)
    if c["effect"] == "destructive":
        raise PermissionError("%s is destructive: no CLI route from the registry" % cid)
    if not c["run"].get("cli"):
        raise ValueError("%s has no CLI route (%s)" % (cid, doc.get("parity_exempt", {}).get(cid, "studio only")))
    return _argv(c, args, yes)


def _argv(c, args, yes=False):
    """to_argv without the destructive refusal: docs/CLI.md renders the flash examples (dry runs)."""
    cli = c["run"]["cli"]
    given = {k: v for k, v in validate(c["args"], args).items() if k in args}
    pos = cli.get("positional", [])
    argv = list(cli["cmd"])
    for k in pos:
        if k in given:
            v = given[k]
            argv += [str(x) for x in v] if isinstance(v, list) else [str(v)]
    for k in c["args"].get("properties", {}):
        if k in pos or k not in given:
            continue
        v, flag = given[k], "--" + k.replace("_", "-")
        if v is True:
            argv.append(flag)
        elif isinstance(v, list):
            argv += ["%s=%s" % (flag, x) for x in v]
        elif v is not False:
            argv.append("%s=%s" % (flag, v))
    if yes and c["effect"] == "device" and cli.get("yes"):
        argv.append(cli["yes"])
    return argv


def agent_policy(cmd, doc):
    """allow | approve | typed-approval | deny. `agent: "deny"` only tightens."""
    return "deny" if cmd.get("agent") == "deny" else doc["agent_defaults"][cmd["effect"]]


def when_ok(cmd, ctx):
    """AND of context keys, "!" negates, unknown key = false. Not a safety control."""
    return all(not ctx.get(k[1:]) if k.startswith("!") else bool(ctx.get(k)) for k in cmd.get("when", []))


# ---- registry lint --------------------------------------------------------------------------------

def _check_args(cid, schema, p):
    if schema.get("type") != "object" or schema.get("additionalProperties") is not False:
        p.append("%s: args must be an object schema with additionalProperties false" % cid)
    props = schema.get("properties", {})
    for r in schema.get("required", []):
        if r not in props:
            p.append("%s: required %r is not a property" % (cid, r))
    for k, s in props.items():
        where = "%s.%s" % (cid, k)
        if BANNED_ARG.search(k):
            p.append("%s: addresses, registers and raw bytes are not arguments" % where)
        for sub in ([s, s["items"]] if "items" in s else [s]):
            if set(sub) - ARG_KEYS:
                p.append("%s: unknown keywords %s" % (where, sorted(set(sub) - ARG_KEYS)))
            if sub.get("type") not in TYPES:
                p.append("%s: type %r" % (where, sub.get("type")))
            if "format" in sub and sub["format"] not in FORMATS:
                p.append("%s: format %r" % (where, sub["format"]))
            xp = sub.get("x-sprl-path")
            if xp is not None and (xp.get("kind") not in PATH_KINDS or not isinstance(xp.get("must_exist"), bool)):
                p.append("%s: bad x-sprl-path" % where)
        if "items" in s and (s.get("type") != "array" or s["items"].get("type") == "array"):
            p.append("%s: items only on a flat array" % where)
        if "default" in s and _one(k, s, s["default"])[1]:
            p.append("%s: default does not validate" % where)


def check(doc):
    """Every problem in the registry, as lines; [] = valid."""
    p = []
    if doc.get("agent_defaults") != AGENT_DEFAULTS:
        p.append("agent_defaults must be %s" % AGENT_DEFAULTS)
    contexts = doc.get("contexts", {})
    exempt = doc.get("parity_exempt", {})
    ids, keys = set(), set()
    for c in doc.get("commands", []):
        cid = c.get("id", "?")
        if not isinstance(cid, str) or len(cid) > 128 or not re.fullmatch(ID_RE, cid) or not cid.startswith("sprl."):
            p.append("%s: bad id (built-ins are sprl.<...>)" % cid)
        if cid in ids:
            p.append("%s: duplicate id" % cid)
        ids.add(cid)
        for f in ("title", "summary", "description"):
            if not isinstance(c.get(f), str) or not c[f].strip():
                p.append("%s: no %s" % (cid, f))
        if "\n" in c.get("summary", ""):
            p.append("%s: summary must be one line" % cid)
        if c.get("category") not in CATEGORIES:
            p.append("%s: category %r" % (cid, c.get("category")))
        eff = c.get("effect")
        if eff not in EFFECTS:
            p.append("%s: effect %r" % (cid, eff))
        if c.get("agent", "deny") != "deny":
            p.append("%s: agent may only be \"deny\"" % cid)
        if bool(c.get("agent")) != bool(c.get("agent_why")):
            p.append("%s: agent \"deny\" and agent_why (the reason, for docs/CLI.md) go together" % cid)
        _check_args(cid, c.get("args", {}), p)
        props = c.get("args", {}).get("properties", {})
        conf = c.get("confirm")
        if eff in ("device", "destructive"):
            if not isinstance(conf, dict) or not conf.get("text"):
                p.append("%s: %s needs confirm.text" % (cid, eff))
            if c.get("dry_run") != "default":
                p.append("%s: %s needs dry_run \"default\"" % (cid, eff))
        if eff == "destructive" and isinstance(conf, dict):
            if not re.fullmatch(r"[A-Z]{4,16}", conf.get("typed", "")):
                p.append("%s: destructive needs confirm.typed (one upper-case word)" % cid)
            if not conf.get("warning"):
                p.append("%s: destructive needs confirm.warning" % cid)
        if isinstance(conf, dict):
            for ph in re.findall(r"\{(\w+)\}", conf.get("text", "")):
                if ph not in props:
                    p.append("%s: confirm placeholder {%s} is not an argument" % (cid, ph))
            for f in conf.get("facts", []):
                if not re.fullmatch(r"[a-z][a-z0-9_]*", f):
                    p.append("%s: fact %r" % (cid, f))
        elif conf is not None:
            p.append("%s: confirm must be an object" % cid)
        if c.get("dry_run", "none") not in DRY_RUN:
            p.append("%s: dry_run %r" % (cid, c.get("dry_run")))
        if c.get("cancel", "none") not in CANCEL:
            p.append("%s: cancel %r" % (cid, c.get("cancel")))
        if not set(c.get("targets", [])) <= TARGETS:
            p.append("%s: targets %r" % (cid, c.get("targets")))
        if "handler" in c and not re.fullmatch(r"python:[a-z_][a-z0-9_.]*:[a-z_][a-z0-9_]*", c["handler"]):
            p.append("%s: handler must be python:<module>:<function>" % cid)
        for w in c.get("when", []):
            if w.lstrip("!") not in contexts:
                p.append("%s: when key %r is not in contexts" % (cid, w))
        kb = c.get("keybinding")
        if kb:
            if kb in keys:
                p.append("%s: keybinding %s already taken" % (cid, kb))
            keys.add(kb)
        run = c.get("run", {})
        cli = run.get("cli")
        gui = run.get("browser") or run.get("host") is True
        if not cli or not cli.get("cmd"):
            if cid not in exempt or not gui:
                p.append("%s: no run.cli and not parity_exempt" % cid)
        else:
            for k in cli.get("positional", []):
                if k not in props:
                    p.append("%s: positional %r is not an argument" % (cid, k))
        if not gui and cid not in exempt:
            p.append("%s: no GUI route (run.browser or run.host) and not parity_exempt" % cid)
        b = run.get("browser")
        if b and b.get("page") == "*" and eff not in ("read", "local"):
            p.append("%s: only read and local commands run on every page" % cid)
        if eff == "destructive" and b and not b.get("handler", "").startswith("handoff:"):
            p.append("%s: destructive browser route must be a handoff:" % cid)
        for ex in c.get("examples", []):
            try:
                validate(c.get("args", {}), ex.get("args"))
            except ValueError as e:
                p.append("%s: example %s: %s" % (cid, ex.get("args"), e))
    for cid, why in exempt.items():
        if cid not in ids or not isinstance(why, str) or not why:
            p.append("parity_exempt %s: unknown id or no reason" % cid)
    return p


# ---- CLI ------------------------------------------------------------------------------------------

# ---- the CLI reference: docs/CLI.md and `sprl help CMD` say the same, built here ------------------

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
YML = os.path.join(REPO, "scripts", "sprl-commands.yml")
CMDS_PY = os.path.join(REPO, "scripts", "sprl_cmds", "commands.py")
EFFECT_TEXT = {"read": "reads only; changes no file and writes no device",
               "local": "changes host files or the sim; never a device",
               "device": "writes to a device",
               "destructive": "irreversible device write"}
TARGET_TEXT = {"usb": "a real SP-1 over USB", "sim": "the virtual SP-1 (sim)", "dry-run": "a dry run with no device"}


def yml_commands(path=YML):
    """[(name, help)] in scripts/sprl-commands.yml order (a flat file; no YAML parser needed)."""
    with open(path, encoding="utf-8") as f:
        return re.findall(r"- name: (\S+)\n\s+class: \S+\n\s+help: (.*)", f.read())


def cli_docstrings(path=CMDS_PY):
    """sprl command name -> its class docstring in scripts/sprl_cmds/commands.py, read with ast
    (importing it needs the workspace tool)."""
    with open(path, encoding="utf-8") as f:
        tree = ast.parse(f.read())
    out = {}
    for node in tree.body:
        if not isinstance(node, ast.ClassDef) or not ast.get_docstring(node):
            continue
        for st in node.body:
            for t in st.targets if isinstance(st, ast.Assign) else []:
                names = t.elts if isinstance(t, ast.Tuple) else [t]
                vals = st.value.elts if isinstance(st.value, ast.Tuple) else [st.value]
                for n, v in zip(names, vals):
                    if isinstance(n, ast.Name) and n.id == "NAME" and isinstance(v, ast.Constant):
                        out[v.value] = inspect.cleandoc(ast.get_docstring(node))
    return out


def _cell(s):
    return str(s).replace("|", "\\|").replace("\n", " ")


def synopsis(c):
    cli, props = c["run"]["cli"], c["args"].get("properties", {})
    pos, req = cli.get("positional", []), c["args"].get("required", [])
    out = ["sprl"] + cli["cmd"]
    for k in pos:
        m = k.upper() + ("..." if props[k]["type"] == "array" else "")
        out.append(m if k in req else "[%s]" % m)
    for k, s in props.items():
        if k not in pos:
            f = "--" + k.replace("_", "-") + ("" if s["type"] == "boolean" else "=" + k.upper())
            out.append(f if k in req else "[%s]" % f)
    if c["effect"] == "device" and cli.get("yes"):
        out.append("[%s]" % cli["yes"])
    return " ".join(out)


def _arg_rows(c):
    cli, props = c["run"].get("cli") or {}, c["args"].get("properties", {})
    rows = ["| Argument | Type | Values | Default | Description |", "|---|---|---|---|---|"]
    for k, s in props.items():
        name = "`%s`" % (k.upper() if k in cli.get("positional", []) else "--" + k.replace("_", "-") if cli else k)
        if k in c["args"].get("required", []):
            name += " (required)"
        t = "list of %s" % s["items"]["type"] if s["type"] == "array" else s["type"]
        sub = s.get("items", s)
        if sub.get("format"):
            t += ", %s" % sub["format"]
        xp = sub.get("x-sprl-path")
        if xp:
            t += " (%s, %s)" % (xp["kind"], "must exist" if xp["must_exist"] else "written")
        vals = []
        if "enum" in sub:
            vals.append(", ".join(str(v) for v in sub["enum"]))
        if "minimum" in sub or "maximum" in sub:
            vals.append("%s..%s" % (_num(sub["minimum"]) if "minimum" in sub else "",
                                    _num(sub["maximum"]) if "maximum" in sub else ""))
        if "minLength" in sub:
            vals.append("at least %d chars" % sub["minLength"])
        if "maxLength" in sub:
            vals.append("at most %d chars" % sub["maxLength"])
        if "pattern" in sub:
            vals.append("`%s`" % sub["pattern"])
        d = s.get("default")
        d = "" if d is None else "`%s`" % (json.dumps(d) if isinstance(d, bool) else d)
        rows.append("| %s | %s | %s | %s | %s |" % (name, t, _cell("; ".join(vals)), _cell(d),
                                                      _cell(s.get("description", ""))))
    return rows


def _studio(doc, c):
    b, cid = c["run"].get("browser"), c["id"]
    if b and b["handler"].startswith("handoff:"):
        return ("palette `%s` opens the %s tab of the %s page and stops there; the page's own checks "
                "and dialog do the rest" % (cid, b["handler"][len("handoff:"):], b["page"]))
    if b:
        return "palette `%s` on %s (page handler `%s`)" % (
            cid, "every page" if b["page"] == "*" else "the %s page" % b["page"], b["handler"])
    if c["run"].get("host"):
        return ("palette `%s` on every studio page: runs on the agent server when one answers "
                "(`/agent-api/run`, after the palette's own confirm), else copies this CLI command" % cid)
    return "none: %s" % doc["parity_exempt"].get(cid, "no studio route")


def _agent(doc, c, agent):
    cid = c["id"]
    if cid in agent.EXCLUDED:
        return "not exposed to agents: %s" % agent.EXCLUDED[cid]
    if agent_policy(c, doc) == "deny":
        return "not exposed to agents: %s" % c["agent_why"]
    out = "tool `%s`, policy `%s`. %s" % (cid, agent_policy(c, doc), agent.TIER[c["effect"]])
    gone = [k for k, s in c["args"].get("properties", {}).items()
            if s.get("format") == "port" or agent.DROPPED_ARG.search(k)]
    if gone:
        out += " Agents can't pass %s." % ", ".join("`%s`" % k for k in gone)
    if c["effect"] in ("device", "destructive"):
        out += " Adds `confirm` (default false: dry run) and `reason` (shown to the approver as the agent's claim)."
    return out


def entry(doc, c, agent):
    """One registry command as Markdown lines."""
    cli = c["run"].get("cli")
    L = ["### %s: %s" % (c["id"], c["title"]), "", c["summary"], "", c["description"], ""]
    if cli:
        L += ["```text", synopsis(c), "```", ""]
    if c["args"].get("properties"):
        L += _arg_rows(c) + [""]
    targets = ", ".join(TARGET_TEXT[t] for t in c.get("targets", []))
    L.append("- Effect: `%s`, %s.%s" % (c["effect"], EFFECT_TEXT[c["effect"]],
                                         " Runs against: %s." % targets if targets else ""))
    conf = c.get("confirm") or {}
    if c.get("dry_run") == "default":
        how = ("`%s`" % cli["yes"] if c["effect"] == "device" and cli and cli.get("yes") else
               "the typed word" if c["effect"] == "destructive" else "confirming")
        L.append("- Dry run: the default. Nothing is written until %s." % how)
    else:
        L.append("- Dry run: none (no device write).")
    if conf:
        L.append("- Confirm: \"%s\" Facts shown: %s." % (conf["text"], ", ".join(conf.get("facts", [])) or "none"))
    if conf.get("typed"):
        L.append("- Typed word: `%s`, typed exactly by a human; no flag or setting replaces it. %s" % (
            conf["typed"], conf["warning"]))
    if c.get("long_running"):
        L.append("- Runs until stopped (Ctrl-C; cancel: %s)." % c.get("cancel", "none"))
    codes = c.get("exit_codes")
    L.append("- Exit codes: %s." % ("; ".join("%s %s" % kv for kv in codes.items()) if codes else
                                    "0 success; non-zero failure (the message says why)"))
    if c.get("when"):
        L.append("- Palette enabled when: %s." % ", ".join(
            "not %s" % w[1:] if w.startswith("!") else w for w in c["when"]))
    if not cli:
        L.append("- CLI: none: %s." % doc["parity_exempt"].get(c["id"], "studio only"))
    L.append("- Studio: %s." % _studio(doc, c))
    L.append("- Agent (MCP): %s" % _agent(doc, c, agent))
    ex = [("sprl " + " ".join(map(shlex.quote, _argv(c, e["args"]))), e.get("note")) for e in c.get("examples", []) if cli]
    if ex:
        L += ["", "Examples:", "", "```text"] + ["%s%s" % (a, "   # " + n if n else "") for a, n in ex] + ["```"]
    return L + [""]


def _agent_extra(doc, agent):
    """sprl agent: the server's subcommands and flags (its argparse tree) and its tool list."""
    L = ["#### Subcommands and flags", "", "From `tools/sprl_agent.py`'s parser.", ""]
    subs = next(a for a in agent.parser()._actions if isinstance(a, argparse._SubParsersAction))
    helps = {a.dest: a.help for a in subs._choices_actions}
    for name, p in subs.choices.items():
        L += ["`sprl agent %s`: %s" % (name, helps[name]), ""]
        acts = [a for a in p._actions if a.help != argparse.SUPPRESS and not isinstance(a, argparse._HelpAction)]
        if acts:
            L += ["| Flag | Values | Default | Description |", "|---|---|---|---|"]
            for a in acts:
                flag = ", ".join(a.option_strings) or (a.metavar or a.dest)
                vals = ", ".join(map(str, a.choices)) if a.choices else "" if a.nargs == 0 else (
                    "repeatable" if isinstance(a, argparse._AppendAction) else "")
                d = "" if a.default in (None, False, [], argparse.SUPPRESS) or a.nargs == 0 else "`%s`" % a.default
                L.append("| `%s` | %s | %s | %s |" % (flag, vals, d, _cell(a.help or "")))
            L.append("")
    L += ["#### Tools an agent gets", "", "`tools/list` of `sprl agent mcp`, the same for every client:", "",
          "| Tool | Effect | Policy | Summary |", "|---|---|---|---|"]
    for c in sorted(agent.exposed(doc), key=lambda c: c["id"]):
        pol = agent_policy(c, doc) if c in doc["commands"] else "allow"
        L.append("| `%s` | %s | %s | %s |" % (c["id"], c["effect"], pol, _cell(c["summary"])))
    return L + [""]


def _agent_mod():
    import sprl_agent   # lazy: sprl_agent imports this module
    return sprl_agent


def sections(doc):
    """sprl command name -> its reference text (Markdown), for every command in the yml, plus
    "" -> the studio-only commands. `sprl help NAME` prints exactly this."""
    agent, notes = _agent_mod(), cli_docstrings()
    out = {}
    for name, _ in yml_commands():
        L = ["```text", notes[name], "```", ""] if name in notes else []
        for c in doc["commands"]:
            if (c["run"].get("cli") or {}).get("cmd", [""])[0] == name:
                L += entry(doc, c, agent)
        if name == "agent":
            L += _agent_extra(doc, agent)
        out[name] = "\n".join(L).rstrip() + "\n"
    rest = [entry(doc, c, agent) for c in doc["commands"] if not c["run"].get("cli")]
    out[""] = "\n".join(sum(rest, [])).rstrip() + "\n"
    return out


def docs(doc):
    """docs/CLI.md."""
    sec = sections(doc)
    rows = "\n".join("| [`sprl %s`](#sprl-%s) | %s |" % (n, n, _cell(h)) for n, h in yml_commands())
    tiers = "\n".join("| `%s` | %s | `%s` |" % (e, EFFECT_TEXT[e], doc["agent_defaults"][e]) for e in EFFECTS)
    head = """# sprl command reference

Generated by `sprl commands docs` from the command registry (`tools/web/assets/commands.json`),
the command classes in `scripts/sprl_cmds/commands.py` and the agent server's parser
(`tools/sprl_agent.py`). Don't edit it by hand: `tools/tests/test_cli_doc.py` fails when this file
and the generator disagree. Regenerate it from the repo root:

```text
python3 tools/sprl_commands.py docs > docs/CLI.md
```

`sprl help CMD` (or `sprl CMD --help`) prints the same section as below, then the parser's own
usage and options. `sprl commands list --json` prints the registry itself, for scripts and agents.
A tutorial for driving all this from an agent: [tutorials/agent.md](tutorials/agent.md).

## Conventions

Every command has an effect tier. It decides what the command may touch, whether it dry-runs, and
what an agent may do with it:

| Effect | Meaning | Agent default |
|---|---|---|
%s

- **Dry run.** Device and destructive commands are dry runs by default: they run every check,
  print what they would write and send nothing. Device commands write with their flag (`--yes`).
  Destructive ones write only when a human types the confirmation word.
- **Typed word.** Flashing replaces the stock TE firmware for good, so it needs the word `ERASE`,
  typed exactly by a human: on the CLI, in the studio's dialog, or on the agent approval channel.
  No flag, setting or agent can supply it.
- **Studio route.** Each command is also a command palette entry (Ctrl+Shift+P, Cmd+Shift+P on a
  Mac, or F1, in the studio and `sprl web`); the palette id is the registry id. A command that
  belongs to another page opens that page first.
- **Agent (MCP).** `sprl agent mcp` serves the registry as MCP tools; the tool name is the
  registry id. Read and local tools run. Device tools are dry runs unless the agent passes
  `confirm: true`, and that runs only with `--allow device-write` or a human approving it.
  Destructive tools run only when a human types the word. Every call goes to the audit log.
- **Arguments.** Synopses and argument tables list what the registry knows: what the palette and
  agents can pass. `sprl help CMD` also shows the parser's own options.

| Command | What it does |
|---|---|
%s
""" % (tiers, rows)
    body = [head]
    for name, _ in yml_commands():
        body.append("## sprl %s\n\n%s" % (name, sec[name]))
    body.append("## Studio-only commands\n\nNo CLI twin: these act on a studio page's own state.\n\n" + sec[""])
    return "\n".join(body).rstrip() + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list", help="list commands").add_argument("--json", action="store_true")
    sub.add_parser("show", help="one command as JSON").add_argument("id")
    sub.add_parser("docs", help="docs/CLI.md (the CLI reference) on stdout")
    a = ap.parse_args(argv)
    try:
        doc = load()
    except (OSError, ValueError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1
    problems = check(doc)
    if problems:
        print("\n".join("error: " + x for x in problems), file=sys.stderr)
        return 1
    if a.cmd == "list":
        if a.json:
            print(json.dumps(doc, indent=2, ensure_ascii=False))
        else:
            for c in doc["commands"]:
                print("%-24s %-11s %s" % (c["id"], c["effect"], c["title"]))
    elif a.cmd == "show":
        try:
            print(json.dumps(command(doc, a.id), indent=2, ensure_ascii=False))
        except KeyError:
            print("error: no command %s" % a.id, file=sys.stderr)
            return 1
    else:
        sys.stdout.write(docs(doc))
    return 0


if __name__ == "__main__":
    sys.exit(main())
