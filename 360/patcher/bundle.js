// node bundle.js out.js
// Packs the patcher modules into one script for the web patcher. It defines `GwgPatch` ({ ENTRY, buildCode, patchSlot }) on the page.
// The output is built from this repository's sources only (no game data), but it is a build product: it is not committed.
'use strict';
const fs = require('fs');
const path = require('path');
const files = ['pe.js', 'x86.js', 'ppc.js', 'xlate.js', 'imports.js', 'xexhash.js', 'gwg_patch.js'];
const [out] = process.argv.slice(2);
if (!out) { console.error('usage: node bundle.js out.js'); process.exit(1); }
let js = '(function (root) {\n"use strict";\nconst defs = {};\nconst cache = {};\n' +
  'function req(name) {\n  if (!cache[name]) { const m = { exports: {} }; cache[name] = m; defs[name](m, m.exports, req); }\n  return cache[name].exports;\n}\n';
for (const f of files) {
  const src = fs.readFileSync(path.join(__dirname, f), 'utf8');
  js += 'defs["./' + f + '"] = function (module, exports, require) {\n' + src + '\n};\n';
}
js += 'root.GwgPatch = req("./gwg_patch.js");\n})(typeof self !== "undefined" ? self : this);\n';
fs.writeFileSync(out, js);
console.log('wrote', out, js.length, 'bytes');
