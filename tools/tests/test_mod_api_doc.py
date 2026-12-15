# SPDX-License-Identifier: Apache-2.0
"""docs/MOD-API.md vs apps/engine/src/lmod.c (and engine.h): every documented function exists
and every registered one is documented, with the same permission; the kept-globals list, the
capped library functions and the numeric argument limits are the same (D-041)."""
import os
import re
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def read(*p):
    with open(os.path.join(REPO, *p), encoding="utf-8") as f:
        return f.read()


def c_api(src):
    """(functions as "lib.fn" or "fn", kept globals) registered by lmod.c."""
    regs = {m.group(1): re.findall(r'\{"(\w+)",', m.group(2))
            for m in re.finditer(r"luaL_Reg (\w+)\[\] = \{(.*?)\{NULL, NULL\}\};", src, re.S)}
    libs = dict(re.findall(r'api\(l, [^,]+, "(\w+)", (\w+)\);', src))   # lib name -> reg table
    fns = {"%s.%s" % (lib, f) for lib, reg in libs.items() for f in regs[reg]}
    fns |= set(regs["base_f"])   # luaL_setfuncs(l, base_f, 0) on the globals
    keep = re.search(r"keep\[\] = \{(.*?)NULL", src, re.S).group(1)
    return fns, set(re.findall(r'"(\w+)"', keep))


def c_perms(src):
    """lib -> permission ("-" if always there), from the api(l, ...) calls."""
    out = {lib: perm.lower() for perm, lib in re.findall(r'api\(l, h->perms & PERM_(\w+), "(\w+)"', src)}
    out.update({lib: "-" for lib in re.findall(r'api\(l, true, "(\w+)"', src)})
    return out


def doc_rows(md):
    """function name -> (permission column, whole row)."""
    return {m.group(1): (m.group(2).strip("` "), m.group(0))
            for m in re.finditer(r"^\| `([\w.]+)\(.*?\| (.*?) \|.*$", md, re.M)}


def num(pattern, text):
    return int(re.search(pattern, text).group(1))


def doc_api(md):
    fns = set(re.findall(r"^\| `([\w.]+)\(", md, re.M))
    kept = re.search(r"^Kept from Lua.*\n(.*)$", md, re.M).group(1)
    return fns, set(re.findall(r"`(\w+)`", kept))


class ModApiDoc(unittest.TestCase):
    def test_functions_and_globals_match(self):
        src = read("apps", "engine", "src", "lmod.c")
        c_fns, c_keep = c_api(src)
        d_fns, d_keep = doc_api(read("docs", "MOD-API.md"))
        self.assertGreater(len(c_fns), 10, "lmod.c parse found too little")
        self.assertEqual(d_fns - c_fns, set(), "documented but not in lmod.c")
        self.assertEqual(c_fns - d_fns, set(), "in lmod.c but not documented")
        self.assertEqual(d_keep, c_keep)
        self.assertIn('lua_setfield(l, 2, "files")', src)   # the `files` global the doc names

    def test_permissions(self):
        src, rows = read("apps", "engine", "src", "lmod.c"), doc_rows(read("docs", "MOD-API.md"))
        perms = c_perms(src)
        self.assertEqual(set(perms), {"led", "input", "fader", "store", "timer"})
        self.assertEqual(set(rows), c_api(src)[0])   # every function has a parsed row
        for fn, (perm, _) in rows.items():
            want = perms[fn.split(".")[0]] if "." in fn else "-"
            self.assertEqual(perm, want, fn)

    def test_capped_functions(self):
        src, md = read("apps", "engine", "src", "lmod.c"), read("docs", "MOD-API.md")
        wrapped = {"%s.%s" % w for w in re.findall(r'wrap\(l, "(\w+)", "(\w+)"', src)}
        doc = set(re.findall(r"`([\w.]+)`", re.search(r"^- Size caps.*$", md, re.M).group(0)))
        self.assertEqual(doc, wrapped)
        self.assertIn('wrap(l, LUA_GNAME, "setmetatable", l_setmetatable)', src)
        self.assertIn("`setmetatable` refuses a metatable with a `__gc` key", md)

    def test_numeric_limits(self):
        src = read("apps", "engine", "src", "lmod.c")
        h = read("apps", "engine", "src", "engine.h")
        rows = {k: v[1].replace(",", "") for k, v in doc_rows(read("docs", "MOD-API.md")).items()}
        leds = num(r"#define ENGINE_LEDS (\d+)", h)
        self.assertIn("LED i = 1..%d" % leds, rows["led.set"])
        self.assertIn("ms = 0..%d" % num(r"ms >= 0 && ms <= (\d+)", src), rows["led.fade"])
        self.assertIn("(1..%d)" % num(r"ms >= 1 && ms <= (\d+)", src), rows["timer.every"])
        self.assertIn("at most %d timers" % num(r"#define TIMERS\s+(\d+)", src), rows["timer.every"])
        self.assertIn("fader i = 1..%d" % num(r"i >= 1 && i <= (\d+), 1, \"fader", src), rows["fader.get"])
        self.assertIn("key (1..%d bytes)" % (num(r"#define KV_KEY (\d+)", h) - 1), rows["store.get"])
        self.assertIn("at most %d bytes" % num(r"#define KV_STR (\d+)", h), rows["store.put"])

    def test_parser_catches_a_missing_function(self):
        src = read("apps", "engine", "src", "lmod.c").replace('{"fade", l_led_fade}, ', "")
        self.assertNotIn("led.fade", c_api(src)[0])


if __name__ == "__main__":
    unittest.main()
