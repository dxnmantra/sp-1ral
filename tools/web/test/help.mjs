// SPDX-License-Identifier: Apache-2.0
// The sp-1ll help page (tools/web/sp-1ll/help.html) kept in step with the studio and the engine:
//   node tools/web/test/help.mjs
// (a) every panel and drawer of the studio (index.html) carries a "?" link, and every help.html#id it links exists
// (b) every effect node type (chains.mjs NODE_TYPES, but empty) has an entry fx-<type>
// (c) every macro preset (chains.mjs MACRO_PRESETS) has an entry macro-<name, spaces as ->
// (d) help.html's own #links land on an id
import fs from "node:fs";
import path from "node:path";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import { NODE_TYPES, MACRO_PRESETS } from "../sp-1ll/chains.mjs";

const DIR = path.join(path.dirname(fileURLToPath(import.meta.url)), "../sp-1ll");
const index = fs.readFileSync(path.join(DIR, "index.html"), "utf8");
const help = fs.readFileSync(path.join(DIR, "help.html"), "utf8");
const ids = new Set([...help.matchAll(/\sid="([^"]+)"/g)].map((m) => m[1]));
let n = 0;
const ok = (cond, msg) => { assert.ok(cond, msg); n++; };

// (a)
const panels = [...index.matchAll(/<section\b[^>]*aria-label="([^"]+)"[\s\S]*?<\/section>/g)];
ok(panels.length >= 15, `index.html: ${panels.length} panels found`);
// a panel with no heading of its own (the tuning plate) is covered by its drawer's "?"
for (const [body, name] of panels) ok(body.includes('href="help.html#') || !body.includes("<h2"), `index.html panel "${name}" has no "?" help link`);
for (const [, name, q] of index.matchAll(/<h2 class="ear">([^<]*)(<a class="qk" href="help\.html#)?/g)) ok(q, `index.html drawer "${name}" has no "?" help link`);
const links = [...index.matchAll(/href="help\.html#([^"]+)"/g)].map((m) => m[1]);
for (const id of links) ok(ids.has(id), `index.html links help.html#${id}, which help.html does not have`);

// (b), (c)
for (const t of NODE_TYPES.filter((t) => t !== "empty")) ok(ids.has(`fx-${t}`), `effect "${t}" has no help entry (id fx-${t})`);
for (const p of MACRO_PRESETS) { const id = `macro-${p.name.replace(/ /g, "-")}`; ok(ids.has(id), `macro preset "${p.name}" has no help entry (id ${id})`); }

// (d)
for (const [, id] of help.matchAll(/href="#([^"]+)"/g)) ok(ids.has(id), `help.html links #${id}, which it does not have`);

console.log(`help: ${n} checks passed (${links.length} studio links, ${ids.size} anchors)`);
