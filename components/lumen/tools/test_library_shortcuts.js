// Run: node tools/test_library_shortcuts.js
"use strict";
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const source = fs.readFileSync(path.join(__dirname, "../lua/library-shortcuts.js"), "utf8");

function game(appid, shortcut, installed, hidden = false) {
  return Object.freeze({ appid, app_type: shortcut ? 0x40000000 : 1, hidden,
    local_per_client_data: Object.freeze({ installed }), BIsShortcut: () => shortcut });
}

const steamGame = game(440, false, true);
const local = game(0x80000001, true, true);
const notInstalled = game(0x80000002, true, false);
const hidden = game(0x80000003, true, true, true);
const apps = new Map([steamGame, local, notInstalled, hidden].map((app) => [app.appid, app]));
class NativeCollection {
  constructor(id, name) { this.id = id; this.displayName = name; }
  SetApps(ids) { this.apps = new Set(ids); }
  get allApps() { return Array.from(this.apps, (id) => apps.get(id)); }
  get visibleApps() { return this.allApps.filter((app) => !app.hidden); }
}
function collection(id, name, list) {
  const result = new NativeCollection(id, name);
  result.SetApps(list.map((app) => app.appid));
  return result;
}
const all = collection("my-games", "All Games", [steamGame]);
const installed = collection("local-install", "Installed", [steamGame]);
const shortcuts = collection("deck-desktop-apps", "Non-Steam", [local, notInstalled, hidden]);
const library = {
  originals: { "all-games": all, "local-install": installed, "deck-desktop-apps": shortcuts },
  source: [local, steamGame, hidden, notInstalled],
  GetCollection(id) { return this.originals[id]; },
  GetCollectionForAppType(id) { assert.equal(id, 1); return { allApps: this.source }; },
};
const tasks = [];
const context = vm.createContext({ window: {}, setTimeout: (fn) => tasks.push(fn) });
vm.runInContext(source, context);
assert.equal(tasks.length, 1, "loads safely before Steam's library is ready");
context.window.collectionStore = library;
const tick = tasks.shift();
tick();
assert.equal(tasks.length, 0);

const allGames = library.GetCollection("all-games");
assert.ok(allGames instanceof NativeCollection);
assert.equal(allGames.id, all.id, "keeps Steam's collection route");
assert.equal(allGames.displayName, all.displayName);
assert.deepEqual([...allGames.apps], [local.appid, steamGame.appid, hidden.appid, notInstalled.appid]);
assert.deepEqual(allGames.visibleApps, [local, steamGame, notInstalled], "native visibility still applies");
assert.deepEqual([...library.GetCollection("local-install").apps], [local.appid, steamGame.appid, hidden.appid]);
assert.equal(library.GetCollection("deck-desktop-apps"), shortcuts, "preserves the original shortcut collection");
assert.deepEqual([...all.apps], [steamGame.appid], "does not mutate the native collection");
assert.ok(local.BIsShortcut(), "launch and shortcut properties still use the real shortcut type");
assert.equal(library.GetCollection("all-games"), allGames, "reuses an unchanged view");

library.source = [steamGame];
assert.equal(library.GetCollection("all-games"), all, "removed shortcuts vanish immediately");
library.source = [local, steamGame];
library.originals["all-games"] = collection("my-games", "All Games", [local, steamGame]);
assert.equal(library.GetCollection("all-games"), library.originals["all-games"],
  "leave clients that already list shortcuts alone");
const patched = library.GetCollection;
vm.runInContext(source, context);
assert.equal(library.GetCollection, patched, "does not wrap a second time on reinjection");
console.log("test_library_shortcuts: ALL PASS");
