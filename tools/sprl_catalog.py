#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check and write mod catalogs (catalog.json, docs/CONTRACTS.md §10).

  sprl_catalog.py check tools/web/catalog/catalog.json [--root .]
  sprl_catalog.py entry blink.sprlmod --source https://... --licence Apache-2.0

check: the schema; with --root, every relative `source` (a mod directory) is packed with
sprl_mod.py and its size, sha256, name, version, icon and api must match the entry. https
sources are not fetched. entry: prints the catalog entry of a .sprlmod. Mods only (DP-08):
native .sprl images are not listed until signing exists. Stdlib only; no network.
"""
import argparse
import hashlib
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sprl_mod  # noqa: E402

KEYS = {"name", "version", "kind", "api", "icon", "size", "sha256", "licence", "source"}
ENTRIES_MAX = 256
SHA = re.compile(r"[0-9a-f]{64}\Z")
LICENCE = re.compile(r"[A-Za-z0-9.+-]+( (AND|OR|WITH) [A-Za-z0-9.+-]+)*\Z")   # SPDX expression, no ()
HTTPS = re.compile(r"https://[A-Za-z0-9.-]+(:[0-9]+)?(/[A-Za-z0-9._~%/+@=-]*)?\Z")
REL = re.compile(r"[A-Za-z0-9_-][A-Za-z0-9._-]*(/[A-Za-z0-9_-][A-Za-z0-9._-]*)*\Z")   # no "..", no "/x"


def entry_errors(e):
    """Problems with one catalog entry; [] if none."""
    if not isinstance(e, dict) or set(e) != KEYS:
        return ["keys must be exactly %s" % sorted(KEYS)]
    errs = []
    if e["kind"] != "mod":
        errs.append("kind must be \"mod\" (native apps are not listed until signing exists, DP-08)")
    try:
        sprl_mod._check_manifest({"name": e["name"], "version": e["version"], "author": "-",
                                  "api": e["api"], "icon": e["icon"], "permissions": []})
    except sprl_mod.ModError as x:
        errs.append(str(x).replace("manifest ", ""))
    s = e["size"]
    if not isinstance(s, int) or isinstance(s, bool) or not sprl_mod.HEADER_SIZE < s <= sprl_mod.MOD_MAX:
        errs.append("size: want %d..%d bytes" % (sprl_mod.HEADER_SIZE + 1, sprl_mod.MOD_MAX))
    if not isinstance(e["sha256"], str) or not SHA.match(e["sha256"]):
        errs.append("sha256: want 64 lowercase hex digits (of the whole .sprlmod)")
    if not isinstance(e["licence"], str) or len(e["licence"]) > 64 or not LICENCE.match(e["licence"]):
        errs.append("licence: want an SPDX identifier or expression (max 64 chars)")
    src = e["source"]
    if not isinstance(src, str) or len(src) > 200 or not (HTTPS.match(src) or REL.match(src)):
        errs.append("source: want an https:// URL or a relative path without '..' (max 200 chars)")
    return errs


def errors(cat, root=None):
    """Problems with a whole catalog; [] if none. root: base dir for relative sources."""
    if not isinstance(cat, dict) or set(cat) != {"catalog", "mods"} or cat["catalog"] != 1 \
            or not isinstance(cat["mods"], list):
        return ['want {"catalog": 1, "mods": [...]}']
    if len(cat["mods"]) > ENTRIES_MAX:
        return ["at most %d entries" % ENTRIES_MAX]
    out, seen = [], set()
    for i, e in enumerate(cat["mods"]):
        where = "mods[%d]" % i
        errs = entry_errors(e)
        if not errs:
            where += " (%s %s)" % (e["name"], e["version"])
            if (e["name"], e["version"]) in seen:
                errs.append("duplicate name + version")
            seen.add((e["name"], e["version"]))
            if root is not None and REL.match(e["source"]):
                errs += _match_source(e, os.path.join(root, e["source"]))
        out += ["%s: %s" % (where, x) for x in errs]
    return out


def entry(blob, source, licence):
    """Catalog entry for a .sprlmod (checked with sprl_mod.check)."""
    m = sprl_mod.check(blob)["manifest"]
    return {"name": m["name"], "version": m["version"], "kind": "mod", "api": m["api"], "icon": m["icon"],
            "size": len(blob), "sha256": hashlib.sha256(blob).hexdigest(), "licence": licence, "source": source}


def _match_source(e, d):
    try:
        want = entry(sprl_mod.pack(d), e["source"], e["licence"])
    except (sprl_mod.ModError, OSError) as x:
        return ["source %s: %s" % (e["source"], x)]
    return ["%s %r, but the packed source has %r" % (k, e[k], want[k]) for k in sorted(KEYS) if e[k] != want[k]]


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("check", help="validate a catalog.json")
    c.add_argument("catalog")
    c.add_argument("--root", help="base dir of relative sources: pack them and compare")
    n = sub.add_parser("entry", help="print the catalog entry of a .sprlmod")
    n.add_argument("mod")
    n.add_argument("--source", required=True, help="https:// URL or relative path of the mod source")
    n.add_argument("--licence", required=True, help="SPDX identifier, e.g. Apache-2.0")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "entry":
            with open(a.mod, "rb") as f:
                e = entry(f.read(), a.source, a.licence)
            errs = entry_errors(e)
            if not errs:
                print(json.dumps(e, indent=2))
                return 0
        else:
            with open(a.catalog, encoding="utf-8") as f:
                cat = json.load(f)
            errs = errors(cat, a.root)
            if not errs:
                print("OK %s: %d mods" % (a.catalog, len(cat["mods"])))
                return 0
    except (OSError, ValueError, sprl_mod.ModError) as x:
        errs = [str(x)]
    for x in errs:
        print("error: %s" % x, file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
