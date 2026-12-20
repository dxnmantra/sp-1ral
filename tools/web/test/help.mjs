// SPDX-License-Identifier: Apache-2.0
// The sp-1ll help page (tools/web/sp-1ll/help.html) kept in step with the studio and the engine:
//   node tools/web/test/help.mjs
// (a) every panel and drawer of the studio (index.html) carries a "?" link, and every help.html#id it links exists
// (b) every effect node type (chains.mjs NODE_TYPES, but empty) has an entry fx-<type>
// (c) every macro preset (chains.mjs MACRO_PRESETS) has an entry macro-<name, spaces as ->
// (d) help.html's own #links land on an id
// (e) every set setting the studio shows (page.mjs showSet) is named in #set-settings; every pad mode it offers and
//     every key routing (set.mjs) has an entry in #pad-modes / #key-routing
import fs from "node:fs";
import path from "node:path";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import { NODE_TYPES, MACRO_PRESETS } from "../sp-1ll/chains.mjs";
import { KEY_ROUTINGS } from "../sp-1ll/set.mjs";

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

// (e)
const section = (id) => help.match(new RegExp(`<section[^>]*id="${id}"[\\s\\S]*?</section>`))?.[0] || "";
const dts = (id) => [...section(id).matchAll(/<dt>([\s\S]*?)<\/dt>/g)].map((m) => m[1].replace(/<[^>]+>/g, ""));
const page = fs.readFileSync(path.join(DIR, "page.mjs"), "utf8"), show = page.slice(page.indexOf("function showSet"), page.indexOf("$(\"set-lanes\")"));
const labels = [...show.matchAll(/field\("([^"]+)"/g)].map((m) => m[1]);
ok(labels.length >= 13, `page.mjs showSet: ${labels.length} settings found`);
for (const l of labels) ok(dts("set-settings").some((d) => d.split(", ").includes(l)), `set setting "${l}" has no entry in help.html#set-settings`);
const pads = JSON.parse(/field\("function \+ track", sel\(\[\["", "device default"\], \.\.\.(\[[^\]]*\])/.exec(show)?.[1] || "[]");
ok(pads.length >= 4, `page.mjs: ${pads.length} pad modes found`);
for (const p of pads) ok(dts("pad-modes").includes(p), `pad mode "${p}" has no entry in help.html#pad-modes`);
for (const k of KEY_ROUTINGS) ok(section("key-routing").includes(`<code>${k}</code>`), `key routing "${k}" is not named in help.html#key-routing`);

console.log(`help: ${n} checks passed (${links.length} studio links, ${ids.size} anchors)`);
