// Run: node tools/test_cloud_remote_ui.js
// Cloud Saves merge and rendering regressions with mocked local and remote RPCs.
"use strict";

const fs = require("fs");
const path = require("path");
const vm = require("vm");

const menuDir = path.join(__dirname, "..", "lua", "menu");
const core = fs.readFileSync(path.join(menuDir, "01-core.js"), "utf8");
const i18n = fs.readFileSync(path.join(menuDir, "02-i18n.js"), "utf8");
const cloud = fs.readFileSync(path.join(menuDir, "12-cloud-tab.js"), "utf8");
const source = core + "\n" + i18n + "\n" + cloud +
  "\nwindow.__testCloudMerge = typeof cloudMergeApps === \"function\" ? cloudMergeApps : null;" +
  "\nwindow.__testCloudAppsResolved = typeof cloudAppsResolved === \"function\" ? cloudAppsResolved : null;" +
  "\nwindow.__testCloudRemoteSet = typeof cloudRemoteSet === \"function\" ? cloudRemoteSet : null;" +
  "\nwindow.__testCloudBadgeKind = typeof cloudBadgeKind === \"function\" ? cloudBadgeKind : null;" +
  "\nwindow.__testCloudComparableDraft = typeof cloudComparableDraft === \"function\" ? cloudComparableDraft : null;" +
  "\nwindow.__testCloudRenderAppsSection = cloudRenderAppsSection;\n})();";

const context = {
  window: {},
  document: { createElement: stubElement },
  console: { log() {} },
  setTimeout: () => 0,
  clearTimeout() {},
};
vm.createContext(context);
vm.runInContext(source, context, { filename: "cloud_remote_ui_bundle.js" });

const merge = context.window.__testCloudMerge;
if (typeof merge !== "function") {
  console.error("FAIL: cloudMergeApps is not defined");
  process.exit(1);
}

const resolved = context.window.__testCloudAppsResolved;
if (typeof resolved !== "function") {
  console.error("FAIL: cloudAppsResolved is not defined");
  process.exit(1);
}
eq(resolved(7, {}), false,
  "selected account remains loading before its remote listing resolves");
eq(resolved(7, { 7: {} }), true,
  "selected account becomes renderable after an empty remote listing resolves");
eq(resolved(null, {}), true,
  "a local-only view does not wait for a remote account");

const remoteSet = context.window.__testCloudRemoteSet;
if (typeof remoteSet !== "function") {
  console.error("FAIL: cloudRemoteSet is not defined");
  process.exit(1);
}
const presence = remoteSet([{ appid: 311690 }, 534380]);
eq(presence[311690].statsKnown, false,
  "presence-only remote games mark detailed statistics as unknown");

const merged = merge(
  [{ appid: 534380, account: 7, files: 2, size: 70006 }],
  {
    534380: { appid: 534380, files: 0, size: 0 },
    311690: { appid: 311690, files: 1, size: 5423 },
  },
  7
);

const byId = Object.fromEntries(merged.map((app) => [app.appid, app]));
function eq(got, want, message) {
  if (got !== want) {
    console.error(`FAIL: ${message} (got=${got} want=${want})`);
    process.exit(1);
  }
}

eq(byId[534380].local, true, "game in both locations remains local");
eq(byId[534380].remote, true, "game in both locations remains remote");
eq(byId[534380].files, 2, "game in both locations keeps local file count");
eq(byId[534380].size, 70006, "game in both locations keeps local byte size");
eq(byId[311690].local, false, "remote-only game is not local");
eq(byId[311690].remote, true, "remote-only game is remote");
eq(byId[311690].files, 1, "remote-only game uses remote file count");
eq(byId[311690].size, 5423, "remote-only game uses remote byte size");
eq(byId[311690].statsKnown, true, "structured remote stats remain displayable");

const presenceOnly = merge([], presence, 7)[0];
eq(presenceOnly.statsKnown, false,
  "presence-only remote game never presents made-up zero statistics");

const badgeKind = context.window.__testCloudBadgeKind;
if (typeof badgeKind !== "function") {
  console.error("FAIL: cloudBadgeKind is not defined");
  process.exit(1);
}
eq(badgeKind({ local: true, remote: true }, true), "both",
  "presence in both locations is not mislabeled as synced");
eq(badgeKind({ local: true, remote: false }, true), "local", "local badge kind");
eq(badgeKind({ local: false, remote: true }, true), "cloud", "cloud badge kind");

const comparableDraft = context.window.__testCloudComparableDraft;
if (typeof comparableDraft !== "function") {
  console.error("FAIL: cloudComparableDraft is not defined");
  process.exit(1);
}
const pendingAuth = comparableDraft({
  provider: "local", sync_activity: false, sign_out_provider: null,
  settings: { local: {} }, authenticated: { gdrive: true, onedrive: false },
});
eq(pendingAuth.authenticated.gdrive, true,
  "a staged OAuth login remains part of the draft even after selecting another provider");

if (cloud.includes("cloudReadRemoteCache") || cloud.includes("cloudWriteRemoteCache")) {
  console.error("FAIL: stale remote presence cache still influences cloud status");
  process.exit(1);
}

for (const field of ["endpoint", "sign_payload", "allow_insecure_http",
                     "allow_insecure_tls", "ca_cert_path"]) {
  if (!cloud.includes(field)) {
    console.error(`FAIL: provider settings omit upstream field ${field}`);
    process.exit(1);
  }
}

function stubElement() {
  let text = "";
  return {
    children: [],
    style: {},
    events: {},
    classList: { add() {} },
    appendChild(child) { this.children.push(child); },
    setAttribute() {},
    addEventListener(name, handler) { this.events[name] = handler; },
    get textContent() { return text + this.children.map((child) => child.textContent).join("\n"); },
    set textContent(value) { text = String(value); this.children = []; },
  };
}

const S = context.window.__lumenCloudStrings();
for (const locale of ["en", "pt-BR"]) {
  const strings = context.window.__lumenI18n[locale].cloud;
  eq(Boolean(strings.appsRemoteStale && strings.appsNoneLocal), true,
    `${locale} includes the stale notice and local-only empty state`);
}

async function renderList(remote, apps = [{ appid: 534380, account: 7, files: 2, size: 70006 }]) {
  const body = stubElement();
  context.window.Millennium = {
    callServerMethod(_plugin, method, args) {
      if (method === "LumenCloudApps") {
        return Promise.resolve(JSON.stringify({ success: true, apps, accounts: [{ id: 7 }] }));
      }
      eq(method, "LumenCloudRemoteApps", "only the expected remote RPC is requested");
      const request = JSON.parse(args.json);
      eq(request.account, 7, "remote RPC receives the selected account");
      eq(JSON.stringify(request.local_appids), JSON.stringify(apps.map((app) => app.appid)),
        "remote RPC receives local app IDs");
      eq(body.textContent.includes(S.appsLoading), true,
        "games list stays loading until the initial remote request resolves");
      return Promise.resolve(JSON.stringify(remote));
    },
  };
  await context.window.__testCloudRenderAppsSection(body, S, { provider: "gdrive", authenticated: true });
  return body.textContent;
}

async function testRendering() {
  const failure = { success: false, error: "HTTP 429" };
  const stale = { success: true, stale: true, appids: [534380, 311690] };
  const failedList = await renderList(failure);
  eq(failedList.includes(S.appsRemoteFail + failure.error), true, "remote failure is shown");
  eq(failedList.includes("App 534380"), true, "remote failure keeps local saves visible");
  eq(failedList.includes(S.badgeLocal), true, "failure labels only known local presence");

  const staleList = await renderList(stale);
  eq(staleList.includes(S.appsRemoteStale), true, "stale results have a notice");
  eq(staleList.includes("App 534380"), true, "stale results keep local saves visible");
  eq(staleList.includes("App 311690"), true, "stale results keep cached cloud saves visible");
  eq(staleList.includes(S.badgeBoth), true, "cached presence is combined with local presence");
  eq(staleList.includes("Synced"), false, "cached presence does not imply equality");

  for (const [response, notice] of [
    [failure, S.appsRemoteFail],
    [{ ...stale, appids: [] }, S.appsRemoteStale],
  ]) {
    const empty = await renderList(response, []);
    eq(empty.includes(notice), true, "remote warning is visible without saves");
    eq(empty.includes(S.appsNoneLocal), true, "empty view reports only known local absence");
    eq(empty.includes(S.appsNone), false, "empty view does not claim cloud saves are absent");
  }

  const fresh = await renderList({ success: true, stale: false, appids: [] }, []);
  eq(fresh.includes(S.appsNone), true, "an empty fresh listing still shows the normal empty state");
  eq(fresh.includes(S.appsRemoteStale), false, "fresh results do not show a stale notice");

  const detailed = await renderList({ success: true, apps: [{ appid: 311690, files: 1, size: 5423 }] });
  eq(detailed.includes("1 " + S.appsFiles + " \u2022 5.3 KB"), true, "structured cloud stats are rendered");
}

async function testGameSettings() {
  const body = stubElement();
  const requests = [];
  const shortcut = { appid: 4026531841, account: 7, name: "Example shortcut", shortcut: true,
    enabled: false };
  const art = "data:image/png;base64,Y292ZXI=";
  context.window.Millennium = {
    async callServerMethod(_plugin, method, args) {
      if (method === "LumenCloudApps") return JSON.stringify({ success: true, apps: [],
        accounts: [{ id: 7 }], games: [
          { appid: 440, name: "TF2", owned: false, enabled: true },
          { appid: 620, name: "Portal 2", owned: true, enabled: false },
          shortcut,
        ] });
      if (method === "LumenCloudShortcutArtwork") {
        eq(JSON.parse(args.json).appid, shortcut.appid, "asks for shortcut art only for the shortcut");
        return JSON.stringify({ art });
      }
      eq(method, "LumenCloudSetGame", "toggle uses per-game RPC, not provider settings");
      const request = JSON.parse(args.json);
      requests.push(request);
      return JSON.stringify({ success: true, game: Object.assign({},
        request.shortcut ? shortcut : null, request) });
    },
  };
  await context.window.__testCloudRenderAppsSection(body, S, { provider: "local" });
  const elements = (parent) => parent.children.flatMap((child) => [child, ...elements(child)]);
  const switches = elements(body).filter((e) => e.type === "checkbox");
  eq(switches.length, 3, "games without backups still have toggles");
  eq(switches[0].checked, true, "non-owned Steam toggle defaults on");
  eq(switches[1].checked, false, "owned Steam toggle defaults off");
  eq(body.textContent.includes(S.gameOwned), true, "owned Steam game shows account label");
  eq(switches[2].checked, false, "shortcut defaults off");
  switches[0].checked = false;
  switches[0].events.change();
  eq(requests[0].appid, 440, "Steam toggle sends the correct app ID");
  eq(requests[0].enabled, false, "Steam toggle sends the disabled choice");
  switches[1].checked = true;
  switches[1].events.change();
  eq(requests[1].appid, 620, "owned Steam toggle sends the correct app ID");
  eq(requests[1].enabled, true, "owned Steam toggle allows opting in to CloudRedirect");
  const savePath = elements(body).find((e) => e.placeholder === S.gamePathPlaceholder);
  savePath.value = "/mnt/game/saves";
  switches[2].checked = true;
  switches[2].events.change();
  eq(requests[2].account, 7, "shortcut set is scoped to its Steam account");
  eq(requests[2].path, savePath.value, "enabling a shortcut stores the manual path");
  await new Promise((resolve) => setImmediate(resolve));
  eq(body.textContent.includes(S.gameNativeCloudHint), true, "enabled shortcuts do not imply native availability");
  eq(elements(body).some((e) => e.className === "lumen-cap" && e.src === art), true,
    "non-Steam artwork uses the same Library capsule layout");
  eq(elements(body).some((e) => e.readOnly), false, "no launch command to copy");
}

async function testPortableShortcutMatchAndLink() {
  const body = stubElement();
  const setCalls = [];
  const metaCalls = [];
  const localShortcut = {
    appid: 4112222222,
    account: 7,
    name: "Hollow Knight",
    shortcut: true,
    enabled: false,
    path: "",
    cloud_id: 4193870645,
    cloud_key: "hollow knight",
    cloud_name: "Hollow Knight",
    cloud_id_pinned: false,
    legacy_id: false,
  };
  const unmatchedLegacyId = 2273303451;
  context.window.Millennium = {
    async callServerMethod(_plugin, method, args) {
      if (method === "LumenCloudApps") {
        return JSON.stringify({
          success: true,
          apps: [],
          accounts: [{ id: 7 }],
          games: [localShortcut],
        });
      }
      if (method === "LumenCloudRemoteApps") {
        return JSON.stringify({
          success: true,
          stale: false,
          appids: [4193870645, unmatchedLegacyId],
        });
      }
      if (method === "LumenCloudShortcutMeta") {
        const req = JSON.parse(args.json);
        metaCalls.push(req);
        return JSON.stringify({
          success: true,
          shortcuts: [{
            app_id: unmatchedLegacyId,
            valid: true,
            legacy: true,
            shortcut_name: "",
            shortcut_key: "",
            cn: 3,
            files: 2,
            size: 2048,
          }],
        });
      }
      if (method === "LumenCloudShortcutArtwork") {
        return JSON.stringify({ art: null });
      }
      if (method === "LumenCloudSetGame") {
        const req = JSON.parse(args.json);
        setCalls.push(req);
        return JSON.stringify({
          success: true,
          game: Object.assign({}, localShortcut, {
            path: req.path || "",
            enabled: req.enabled,
            cloud_id: req.cloud_id || localShortcut.cloud_id,
            cloud_key: req.cloud_key || "",
            legacy_id: !req.cloud_key,
            cloud_id_pinned: true,
          }),
        });
      }
      throw new Error("unexpected RPC: " + method);
    },
  };

  await context.window.__testCloudRenderAppsSection(body, S, { provider: "gdrive", authenticated: true });
  await new Promise((resolve) => setImmediate(resolve));

  const text = body.textContent;
  eq(text.includes("Hollow Knight"), true, "local shortcut renders with its Steam name");
  eq(text.includes(S.badgeCloud), true, "auto-matched portable cloud_id attaches Cloud badge to local shortcut");
  eq(text.includes("App 4193870645"), false, "matched portable cloud_id does NOT create a duplicate orphan card");
  eq(metaCalls.length, 1, "metadata inspected only once for unmatched remote shortcuts");
  eq(JSON.stringify(metaCalls[0].appids), JSON.stringify([unmatchedLegacyId]),
    "already-matched portable cloud_id is excluded from metadata inspection");

  // 1-click link to legacy slot when save path is filled
  const elements = (parent) => parent.children.flatMap((child) => [child, ...elements(child)]);
  const pathInput = elements(body).find((e) => e.placeholder === S.gamePathPlaceholder);
  const linkSelect = elements(body).find((e) => e.className === "lumen-cloud-acctsel" &&
    e.children.some((o) => o.value === String(unmatchedLegacyId)));
  eq(Boolean(linkSelect), true, "unmatched legacy cloud slot appears in 1-click link selector");
  pathInput.value = "/home/user/saves/old";
  linkSelect.value = String(unmatchedLegacyId);
  linkSelect.events.change();
  await new Promise((resolve) => setImmediate(resolve));

  eq(setCalls.length, 1, "1-click link immediately persists cloud_id");
  eq(setCalls[0].cloud_id, unmatchedLegacyId, "1-click link sends the selected legacy cloud_id");
  eq(setCalls[0].path, "/home/user/saves/old", "1-click link includes the entered save path");
}

function testSteamAppCategories() {
  const injector = fs.readFileSync(path.join(menuDir, "..", "injector.lua"), "utf8");
  const expr = injector.match(/function injector\.cloud_game_types_expr[^]*?\[\[([^]*?)\]\]/)[1];
  const types = { 440: 1, 701: 4, 702: 2, 703: 32, 704: 8, 705: 0 };
  const window = { appStore: { GetAppOverviewByAppID: (id) =>
    id in types ? { app_type: types[id] } : null } };
  const result = vm.runInNewContext(expr + "[440,701,702,703,704,705,706])", { window });
  eq(result[440], true, "games pass Steam library classification");
  eq(result[704], true, "playable demos pass Steam library classification");
  for (const id of [701, 702, 703]) eq(result[id], false, "tools, software and DLC aren't games");
  eq(result[705], undefined, "unclassified entries don't masquerade as games");
  eq(result[706], undefined, "missing metadata remains distinguishable from tools");
}

async function testSteamShortcutIcon() {
  const injector = fs.readFileSync(path.join(menuDir, "..", "injector.lua"), "utf8");
  const expr = injector.match(/function injector\.cloud_shortcut_icon_expr[^]*?\[\[([^]*?)\]\]/)[1];
  const id = 4026531841;
  const icon = "data:image/png;base64,aWNvbg==";
  let requests = 0;
  const window = { loginStore: { accountName: "Player" }, appStore: {
    GetAppOverviewByAppID(appid) { eq(appid, id, "looks up the native shortcut"); return { BIsShortcut: () => true }; },
    GetIconURLForApp() { return ++requests > 1 ? icon : null; },
  } };
  const run = () => vm.runInNewContext(expr + "id,'player')", { window, id, setTimeout });
  eq(await run(), icon, "library icon can become available asynchronously");
  window.loginStore.accountName = "other";
  eq(await run(), null, "another Steam user's icon is not returned");
}

testRendering().then(testGameSettings).then(testPortableShortcutMatchAndLink).then(testSteamAppCategories).then(testSteamShortcutIcon).then(() => {
  console.log("test_cloud_remote_ui: ALL PASS");
}).catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
