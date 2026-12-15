// SPDX-License-Identifier: Apache-2.0
// Headless twin of the editors' Export buttons: same code, prints the file to stdout.
//   node tools/web/editors/export.mjs led design.json > mymod/leds.lua
//   node tools/web/editors/export.mjs input map.json > mymod/inputs.lua
//   node tools/web/editors/export.mjs manifest manifest-draft.json > mymod/manifest.json
// The JSON input is what the editor's "Save" button writes. Exit 1 with the problems.
import fs from "node:fs";
import { ledExport, inputExport, manifestExport } from "./editors.mjs";

const kinds = { led: ledExport, input: inputExport, manifest: manifestExport };
const [kind, file] = process.argv.slice(2);
if (!kinds[kind] || !file) {
  console.error("usage: export.mjs led|input|manifest FILE.json");
  process.exit(2);
}
try {
  process.stdout.write(kinds[kind](JSON.parse(fs.readFileSync(file, "utf8"))));
} catch (e) {
  console.error(`${file}: ${e.message}`);
  process.exit(1);
}
