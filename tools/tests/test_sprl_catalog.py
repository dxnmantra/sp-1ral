# SPDX-License-Identifier: Apache-2.0
"""tools/sprl_catalog.py (CONTRACTS §10) and the preview server's allowlist for the library
page (tools/sprl_sim.py SERVED). No device, no sim, no browser."""
import copy
import http.client
import io
import json
import os
import shutil
import sys
import tempfile
import threading
import unittest
from contextlib import redirect_stderr, redirect_stdout
from http.server import ThreadingHTTPServer

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)
import sprl_catalog  # noqa: E402
import sprl_mod  # noqa: E402
import sprl_sim  # noqa: E402

CATALOG = os.path.join(TOOLS, "web", "catalog", "catalog.json")


def shipped():
    with open(CATALOG) as f:
        return json.load(f)


def run(argv):
    out, err = io.StringIO(), io.StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        rc = sprl_catalog.main(argv)
    return rc, out.getvalue() + err.getvalue()


class Catalog(unittest.TestCase):
    def test_shipped_catalog_matches_packed_examples(self):
        self.assertEqual(sprl_catalog.errors(shipped(), REPO), [])
        self.assertEqual(run(["check", CATALOG, "--root", REPO])[0], 0)

    def test_entry_round_trip(self):
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d)
        p = os.path.join(d, "blink.sprlmod")
        with open(p, "wb") as f:
            f.write(sprl_mod.pack(os.path.join(REPO, "mods", "examples", "blink")))
        rc, out = run(["entry", p, "--source", "mods/examples/blink", "--license", "Apache-2.0"])
        self.assertEqual(rc, 0, out)
        self.assertEqual(json.loads(out), shipped()["mods"][0])
        self.assertEqual(run(["entry", p, "--source", "../x", "--license", "Apache-2.0"])[0], 1)

    def test_refusals(self):
        good = shipped()["mods"][0]
        bad = [
            ({"kind": "app"}, "kind must be"),                 # mods only
            ({"name": ""}, "name"), ({"name": "x" * 32}, "name"), ({"version": "1" * 16}, "version"),
            ({"api": 2}, "api"), ({"icon": 256}, "icon"), ({"icon": True}, "icon"),
            ({"size": 96}, "size"), ({"size": 32769}, "size"), ({"size": "470"}, "size"),
            ({"sha256": "AB" * 32}, "sha256"), ({"sha256": "ab"}, "sha256"),
            ({"license": ""}, "license"), ({"license": "MIT; rm -rf"}, "license"),
            ({"source": "http://example.com/m"}, "source"), ({"source": "../mods/x"}, "source"),
            ({"source": "/etc/passwd"}, "source"), ({"source": "mods/../x"}, "source"),
            ({"source": "javascript:alert(1)"}, "source"), ({"source": "https://a b"}, "source"),
        ]
        for change, want in bad:
            e = dict(good, **change)
            errs = sprl_catalog.errors({"catalog": 1, "mods": [e]})
            self.assertTrue(errs and want in errs[0], (change, errs))
        e = dict(good)
        del e["license"]
        self.assertIn("keys must be exactly", sprl_catalog.errors({"catalog": 1, "mods": [e]})[0])
        self.assertEqual(sprl_catalog.errors({"catalog": 2, "mods": []}), ['want {"catalog": 1, "mods": [...]}'])
        self.assertIn("duplicate", sprl_catalog.errors({"catalog": 1, "mods": [good, good]})[0])
        ok = dict(good, source="https://example.org/mods/blink-1.0.sprlmod", license="MIT OR Apache-2.0")
        self.assertEqual(sprl_catalog.errors({"catalog": 1, "mods": [ok]}, REPO), [])   # https: not fetched

    def test_root_check_catches_a_wrong_hash_or_size(self):
        cat = shipped()
        for k, v in (("sha256", "0" * 64), ("size", 471), ("version", "1.1"), ("icon", 1)):
            c = copy.deepcopy(cat)
            c["mods"][1][k] = v
            errs = sprl_catalog.errors(c, REPO)
            self.assertEqual(len(errs), 1, errs)
            self.assertIn("mods[1]", errs[0])
            self.assertIn(k, errs[0])
        c = copy.deepcopy(cat)
        c["mods"][0]["source"] = "mods/examples/nope"
        self.assertIn("source mods/examples/nope", sprl_catalog.errors(c, REPO)[0])


class LoneSurrogate(unittest.TestCase):
    def test_pack_refuses_cleanly(self):   # an error message, not a traceback
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d)
        with open(os.path.join(d, "manifest.json"), "w") as f:
            f.write('{"name":"a\\ud800","version":"1","author":"x","api":1,"icon":1,"permissions":[]}')
        with open(os.path.join(d, "main.lua"), "w") as f:
            f.write("log(1)\n")
        err = io.StringIO()
        with redirect_stderr(err):
            rc = sprl_mod.main(["pack", d, "-o", os.path.join(d, "m.sprlmod")])
        self.assertEqual(rc, 1)
        self.assertIn("manifest name", err.getvalue())


class Served(unittest.TestCase):
    """The library page is served by the preview server, and nothing else new is."""

    def setUp(self):
        self.srv = ThreadingHTTPServer(("127.0.0.1", 0), sprl_sim.Handler)
        self.srv.daemon_threads = True
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.addCleanup(self.srv.server_close)
        self.addCleanup(self.srv.shutdown)

    def get(self, path):
        c = http.client.HTTPConnection("127.0.0.1", self.srv.server_address[1], timeout=10)
        self.addCleanup(c.close)
        c.request("GET", path)
        r = c.getresponse()
        return r.status, r.getheader("Content-Type"), r.read()

    def test_allowlist(self):
        self.assertEqual(sprl_sim.SERVED, ("preview", "editors", "catalog", "device", "assets", "agent", "sp-1ll"))
        self.assertEqual(sprl_sim.SERVED_FILES, ("sprl.js",))
        for path in ("/catalog/", "/editors/", "/catalog/?v=1", "/catalog/index.html", "/catalog/catalog.json", "/editors/index.html",
                     "/editors/led.html", "/editors/input.html", "/editors/manifest.html",
                     "/editors/editors.css", "/preview/preview.js", "/assets/theme.css", "/assets/device.mjs", "/assets/sp1-front.svg"):
            self.assertEqual(self.get(path)[0], 200, path)
        status, ctype, body = self.get("/editors/editors.mjs")   # module scripts need a JS type
        self.assertEqual((status, ctype), (200, "text/javascript"))
        for path, want in (("/assets/palette/registry.mjs", "text/javascript"), ("/assets/palette/palette.mjs", "text/javascript"),
                           ("/assets/palette/palette.css", "text/css"), ("/assets/palette/arg-vectors.json", "application/json"),
                           ("/assets/commands.json", "application/json")):   # the palette module folder
            self.assertEqual(self.get(path)[:2], (200, want), path)
        status, ctype, body = self.get("/assets/fonts/Inter-Regular-latin.woff2")   # bundled fonts
        self.assertEqual((status, ctype, body[:4]), (200, "font/woff2", b"wOF2"))
        status, ctype, body = self.get("/device/../sprl.js")   # the one top-level file: the installer protocol
        self.assertEqual((status, "javascript" in ctype, b"USB_PID" in body), (200, True, True))
        self.assertEqual(json.loads(self.get("/catalog/catalog.json")[2]), shipped())
        self.assertIn(b"Mod library", self.get("/catalog/")[2])   # dir -> its index.html
        self.assertIn(b"Mod editors", self.get("/editors/")[2])
        for path in ("/catalog", "/test/", "/test/editors/", "/catalog/../", "/editors/../../", "/test/editors/leds.lua", "/test/run.mjs", "/sprl.js/",
                     "/app.js", "/README.md", "/catalog/../app.js", "/%2e%2e/sprl_catalog.py", "/index.html.bak",
                     "/catalogx/catalog.json", "/editors/../../sprl_sim.py", "/assets", "/assets/../app.js", "/assetsx/theme.css"):
            self.assertEqual(self.get(path)[0], 404, path)


if __name__ == "__main__":
    unittest.main()
