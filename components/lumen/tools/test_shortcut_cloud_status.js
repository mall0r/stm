// Run: node tools/test_shortcut_cloud_status.js [path/to/installed/steamui/sp.js]
"use strict";
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const source = fs.readFileSync(path.join(__dirname, "../lua/shortcut-cloud-status.js"), "utf8");
const appid = 0xf0000001;
const shortcut = Object.freeze({ BIsShortcut: () => true, BIsModOrShortcut: () => true });
const mod = Object.freeze({ BIsShortcut: () => false, BIsModOrShortcut: () => true });
const game = Object.freeze({ BIsShortcut: () => false, BIsModOrShortcut: () => false });
const details = Object.freeze({ unAppID: appid | 0, bCloudAvailable: true,
  bCloudEnabledForApp: true, bCloudEnabledForAccount: true, bHasAnyLocalContent: true,
  eCloudStatus: "conflict", nCloudProgressPercent: 72 });

// The small fixtures keep the installed factory's gate and element shapes,
// without bundling Valve assets or running the client's other modules.
const playbar = `function (module, exports, require) {
  const j = require("React"), u = { tw: require("appStore") }, e = require("jsx");
  const le = () => ({ PlayBarCloudStatusContainer: "native-desktop" });
  function gamepad(ot) {
    if(!ot.details.bCloudEnabledForApp||!ot.details.bCloudEnabledForAccount||!ot.details.bHasAnyLocalContent)return null;let $=u.tw.GetAppOverviewByAppID(ot.details.unAppID);if(!$||$.BIsModOrShortcut())return null;
    return (0,e.jsx)("CloudStatusRow", {
      status: ot.details.eCloudStatus, progress: ot.details.nCloudProgressPercent,
      onFocus: ot.onFocus,
      onActivate: () => SteamClient.Cloud.RetryAppSync(ot.details.unAppID),
    });
  }
  function Ot(ve){return!ve.details.bCloudEnabledForApp||!ve.details.bCloudEnabledForAccount||!ve.details.bHasAnyLocalContent?null:(0,e.jsxs)("div",{className:le().PlayBarCloudStatusContainer,children:[(0,e.jsx)(fe,{...ve})]})}
  function fe(ve){let jt=u.tw.GetAppOverviewByAppID(ve.details.unAppID);if(!jt||jt.BIsModOrShortcut())return null;const $=ve.details.eCloudStatus;
    return { type: "native-desktop-row", status: $,
      keepLocal: () => SteamClient.Cloud.ResolveAppSyncConflict(ve.details.unAppID, true),
      keepRemote: () => SteamClient.Cloud.ResolveAppSyncConflict(ve.details.unAppID, false),
    };
  }
  Object.assign(exports, { gamepad, desktop: Ot });
}`;
const properties = `function (module, exports, require) {
  const a = require("React"), e = require("jsx"), s = { nB: "page" }, Z = () => ({ ShortcutRow: "native-shortcut" });
  const AppPropertiesToken = "#AppProperties_ShortcutPage";
  function yt(Mi){const{details:Yr}=Mi;return Yr.bCloudAvailable ? { type: "native-toggle",
    checked: Yr.bCloudEnabledForApp, onChange: () => SteamClient.Apps.ToggleAppSteamCloudEnabled(Yr.unAppID) } : null;
  }
  exports.shortcut = function (Mi) {
    const { overview: Zt, details: sr } = Mi, Yr = sr.unAppID;
    const dn = () => { Promise.resolve().then(qi=>{qi&&SteamClient.Apps.SetShortcutStartDir(Yr,qi)})};return(0,e.jsxs)(s.nB,{children:[(0,e.jsxs)("div",{className:Z().ShortcutRow})]});
  };
}`;

let overview = shortcut, frame;
const React = {
  useState: () => {
    const owner = frame;
    return [owner.state, (value) => { owner.state = value; }];
  },
  useEffect: (effect, [key]) => {
    if (frame.key === key) return;
    frame.key = key;
    frame.effect = effect;
  },
};
function render(owner, Component, props) {
  frame = owner;
  return Component(props);
}
function flush(owner) {
  if (!owner.effect) return;
  owner.cleanup?.();
  owner.cleanup = owner.effect();
  owner.effect = null;
}
const make = (type, props) => ({ type, props });
const appStore = { GetAppOverviewByAppID: () => overview };
const dependencies = { React, jsx: { jsx: make, jsxs: make }, appStore };
const tasks = new Map(), nativeCalls = [], queries = [];
let timerID = 0;
function harness({ start = true, registered = true, codeGeneration } = {}) {
  const cache = {};
  function requireSteam(id) {
    if (id in dependencies) return dependencies[id];
    if (id in cache) return cache[id];
    const exports = cache[id] = {};
    requireSteam.m[id]({ exports }, exports, requireSteam);
    return exports;
  }
  let storedDetails = details;
  const window = {
    loginStore: { accountName: "player" }, appStore,
    appDetailsStore: {
      GetAppDetails: (id) => id === storedDetails.unAppID ? storedDetails : null,
      AppDetailsChanged: (next) => { storedDetails = next; },
    },
    location: new URL("https://steamloopback.host/index.html"),
    __lumenKey: "test-key",
    __lumenSend(raw) { queries.push(JSON.parse(raw)); },
  };
  window.top = window;
  const context = vm.createContext({ window, queueMicrotask,
    SteamClient: {
      Apps: { ToggleAppSteamCloudEnabled: (id) => nativeCalls.push(["toggle", id]) },
      Cloud: {
        RetryAppSync: (id) => nativeCalls.push(["retry", id]),
        ResolveAppSyncConflict: (id, local) => nativeCalls.push(["conflict", id, local]),
      },
    },
    setTimeout: (fn, delay) => { tasks.set(++timerID, { fn, delay }); return timerID; },
    clearTimeout: (id) => tasks.delete(id),
  }, { codeGeneration });
  window.SteamClient = context.SteamClient;
  const stock = { 89980: vm.runInContext(`(${playbar})`, context), 24053: vm.runInContext(`(${properties})`, context) };
  requireSteam.m = registered ? { ...stock } : {};
  function queue() {
    return window.webpackChunksteamui ??= vm.runInContext("[]", context);
  }
  function startRuntime() {
    // library.js drains the raw array, then replaces push with a callback
    // that registers factories before running the chunk runtime.
    const chunks = queue(), priorPush = chunks.push.bind(chunks);
    const installed = new Set();
    function callback(parent, entry) {
      const [ids, factories, run] = entry;
      if (ids.some((id) => !installed.has(id))) {
        Object.assign(requireSteam.m, factories);
        run?.(requireSteam);
      }
      parent?.(entry);
      for (const id of ids) installed.add(id);
    }
    chunks.forEach(callback.bind(null, null));
    return chunks.push = callback.bind(null, priorPush);
  }
  if (start) startRuntime();
  return { context, requireSteam, window, stock, queue, startRuntime, cache };
}
const tick = async (delay) => {
  const [id, task] = [...tasks].find(([, entry]) => entry.delay === delay);
  tasks.delete(id);
  await task.fn();
};
const reply = (entry, window, payload = { ready: true, account: 77, appid }) => {
  assert.equal(entry.fn, "LumenCloudShortcutStatus");
  assert.equal(entry.k, "test-key");
  window.__lumenResolveShortcutCloud(entry.id, JSON.stringify(payload));
};

function stageFixtures(options) {
  const fixture = harness({ ...options, registered: false });
  vm.runInContext(source, fixture.context);
  fixture.queue().push([[3714], { ...fixture.stock }]);
  return fixture;
}

async function testReactivation({ window }, draw) {
  const store = window.appDetailsStore, id = details.unAppID, owner = {};
  const stale = Object.freeze({ ...details, bCloudAvailable: false });
  const subscriptions = [];
  let immediate;
  window.SteamClient.Apps.RegisterForAppDetails = (appId, callback) => {
    const sub = { appId, callback, closed: 0, unregister() { this.closed++; } };
    subscriptions.push(sub);
    if (immediate) callback(immediate);
    return sub;
  };
  const page = () => draw(owner, { overview: shortcut, details: store.GetAppDetails(id) });
  async function poll(ready) {
    const pending = tick(2000);
    reply(queries.shift(), window, { ready, account: 77, appid });
    await pending;
  }
  assert.equal(page(), null);
  flush(owner);
  reply(queries.shift(), window);
  await Promise.resolve();
  assert.ok(page());

  // A native details update can catch an availability dip between two good
  // readiness polls. Keep the gates, but don't require a remount to recover.
  const downloading = Object.freeze({ ...stale, bCloudEnabledForApp: false,
    eCloudStatus: 7, nCloudProgressPercent: 32 });
  store.AppDetailsChanged(downloading);
  assert.equal(page(), null, "native download status does not override availability");
  await poll(true);
  const duringDownload = subscriptions.shift();
  assert.equal(duringDownload?.appId, id, "resamples lost native availability even while readiness stays true");
  duringDownload.callback({ ...downloading, nCloudProgressPercent: 64 });
  assert.equal(duringDownload.closed, 1);
  assert.equal(store.GetAppDetails(id), downloading, "another unavailable reply must not replace the current details");
  assert.equal(subscriptions.length, 0, "no immediate retry after an unavailable response");

  const progress = Object.freeze({ ...details, eCloudStatus: 7, nCloudProgressPercent: 64 });
  await poll(true);
  const downloadRetry = subscriptions.shift();
  assert.equal(downloadRetry?.appId, id, "bounded retry works without a new native event or readiness edge");
  downloadRetry.callback(progress);
  assert.equal(store.GetAppDetails(id), progress);
  assert.ok(page(), "a fresh native download snapshot restores the row before the transfer finishes");

  const synced = Object.freeze({ ...details, eCloudStatus: 3, nCloudProgressPercent: 0 });
  store.AppDetailsChanged({ ...synced, bCloudAvailable: false, bCloudEnabledForApp: false });
  assert.equal(page(), null);
  await poll(true);
  const afterUpload = subscriptions.shift();
  assert.equal(afterUpload?.appId, id, "a new native snapshot can be checked after upload");
  afterUpload.callback(synced);
  assert.equal(store.GetAppDetails(id), synced);
  assert.ok(page(), "redisplays from the native snapshot without changing readiness or remounting");

  store.AppDetailsChanged(stale);
  for (let attempt = 0; attempt < 3; attempt++) {
    await poll(true);
    const request = subscriptions.shift();
    assert.equal(request?.appId, id);
    request.callback(stale);
  }
  await poll(true);
  assert.equal(subscriptions.length, 0, "do not poll native details indefinitely for one unavailable snapshot");

  await poll(false);
  store.AppDetailsChanged(stale);
  assert.equal(page(), null);
  assert.equal(subscriptions.length, 0, "no extra subscription for a visible row or a disabled shortcut");
  await poll(true);
  assert.equal(page(), null, "readiness cannot replace native availability");
  const sub = subscriptions.shift();
  assert.equal(sub?.appId, id, "reactivation requests fresh details using Steam's original ID");
  sub.callback({ ...details, unAppID: appid + 1 });
  assert.equal(store.GetAppDetails(id), stale);
  sub.callback(details);
  assert.equal(sub.closed, 1);
  assert.equal(store.GetAppDetails(id), details, "passes the exact native response to the store");
  assert.ok(page(), "the same mounted page recovers without launching the game");

  await poll(false);
  store.AppDetailsChanged(stale);
  await poll(true);
  const delayed = subscriptions.shift();
  const optedOut = Object.freeze({ ...details, bCloudEnabledForApp: false });
  store.AppDetailsChanged(optedOut);
  delayed.callback(details);
  assert.equal(store.GetAppDetails(id), optedOut, "a newer native update wins");
  assert.equal(page(), null);
  await poll(true);
  assert.equal(subscriptions.length, 0, "no registration loop while ready");
  immediate = optedOut;
  await poll(false);
  await poll(true);
  assert.equal(subscriptions.shift().closed, 1, "even a synchronous callback releases its handle");
  assert.equal(page(), null, "fresh native opt-out is respected");
  immediate = null;
  for (const reason of ["readiness loss", "account change", "timeout", "unmount"]) {
    await poll(false);
    await poll(true);
    const pending = subscriptions.shift();
    if (reason === "readiness loss") await poll(false);
    if (reason === "account change") window.loginStore.accountName = "other";
    if (reason === "timeout") await tick(1500);
    if (reason === "unmount") owner.cleanup();
    pending.callback(details);
    assert.equal(pending.closed, 1);
    assert.equal(store.GetAppDetails(id), optedOut, `ignore a late snapshot after ${reason}`);
    window.loginStore.accountName = "player";
  }
  assert.equal(tasks.size, 0);
  assert.deepEqual(nativeCalls, [], "reactivation never toggles Cloud or initiates sync");
}

function captureChunk(filename) {
  let entry;
  vm.runInNewContext(fs.readFileSync(filename, "utf8"), {
    self: { webpackChunksteamui: { push: (chunk) => { entry = chunk; } } },
  });
  return entry;
}

async function testInstalledColdAttach(factories, libraries) {
  const shortcutRoute = (id = ":appid") => `/app/${id}/properties/shortcut`;
  const appClass = "native-properties";
  const stockGamepad = Object.freeze({ $$typeof: Symbol.for("react.memo"), type: () => null });
  const stockShortcut = Object.freeze({ ...stockGamepad });
  const playbarSource = String(factories[89980]);
  const stockDesktop = vm.runInNewContext(`(${playbarSource.slice(
    playbarSource.indexOf("function Ot(ve)"), playbarSource.indexOf("function fe(ve)"))})`);
  const PagedSettings = () => null;
  const cloudStates = { VZ: 0, WC: 1, s6: 2, os: 3, Wq: 4, Kh: 5, b6: 6, A1: 7, Am: 8, in: 9, bp: 10 };
  let globalCloud = true;
  const dialogs = [];
  const localWindow = {};
  function setup(options) {
    const fixture = harness({ ...options, registered: false });
    const jsx = {};
    libraries[3326](null, jsx); // Only the pure React JSX runtime, no Steam modules.
    const stockPlaybar = Object.freeze({ sD: stockGamepad });
    const stockProperties = Object.freeze({ eJ: () => null });
    Object.assign(fixture.cache, {
      89980: stockPlaybar, 24053: stockProperties,
      62540: jsx, 90544: { tw: appStore }, 63696: React,
      46521: Object.fromEntries([["TE", "conflict"], ["zI", "retry"], ["aj", "pending"]].map(
        ([method, kind]) => [method, (props, owner) => dialogs.push({ kind, props, owner })])),
      41230: { PA: (type) => ({ $$typeof: Symbol.for("react.memo"), type }) },
      16724: { R7: () => ({ ownerWindow: localWindow }) },
      38850: { Z: "native-focusable" }, 76142: { Y_: cloudStates },
      69385: { CloudSync: "native-icon" }, 47438: { he: "native-tooltip" },
      8658: { A: (...names) => names.filter(Boolean).join(" ") },
      7727: { we: (...args) => args.join(" ") }, 78999: { eJ: "native-clickable" },
      96821: { CloudStatusRow: "native-gamepad", PlayBarCloudStatusContainer: "native-desktop",
        CloudStatusDownloading: "native-download", CloudStatusUploading: "native-upload" },
      50777: { nB: "native-body", XY: "native-group", y4: "native-toggle", xh: "native-link" },
      39828: { VI: (setting) => { assert.equal(setting, "cloud_enabled"); return [globalCloud]; } },
      32951: { br: () => ({ Settings: (page) => dialogs.push({ kind: "settings", page }) }) },
      69766: { j3: () => ({ IS_STEAMOS: false }) }, 78023: { AppProperties: appClass },
      32558: { H: fixture.window.appDetailsStore },
      51414: { q: PagedSettings }, 72500: { BV: { AppProperties: { Shortcut: shortcutRoute } } },
    });
    // Every import used by the Cloud closures must come from the live module
    // cache. No full Steam factory is available to run in this test.
    fixture.requireSteam.m = Object.freeze({ ...factories });
    fixture.requireSteam.O = { j: (id) => id === 3714 };
    fixture.requireSteam.n = (value) => () => value;
    return Object.assign(fixture, { jsx, stockPlaybar, stockProperties });
  }

  const live = setup(), { jsx, window } = live;
  window.location.pathname = "/routes/library/home";
  const nativeJsx = jsx.jsx, cachedModules = Object.keys(live.cache);
  vm.runInContext(source, live.context);
  assert.equal(jsx.jsx, nativeJsx, "JSX is not patched by preloading or pre-DOM evaluation");
  delete window.__lumenKey;
  window.__lumenInstallLiveShortcutCloud();
  assert.equal(jsx.jsx, nativeJsx, "does not hook live JSX before the binding token");
  window.__lumenKey = "test-key";
  window.__lumenInstallLiveShortcutCloud();
  assert.notEqual(jsx.jsx, nativeJsx, "installs with the real Steam bundle and cached exports");
  assert.equal(jsx.jsxs, nativeJsx, "keeps the other JSX API unchanged");
  assert.equal(live.requireSteam(89980), live.stockPlaybar);
  assert.equal(live.requireSteam(24053), live.stockProperties);
  assert.deepEqual(Object.keys(live.cache), cachedModules, "all dependencies were already instantiated");
  assert.equal(live.requireSteam.m[89980], factories[89980]);
  assert.equal(live.requireSteam.m[24053], factories[24053]);
  const installedJsx = jsx.jsx;
  vm.runInContext(source, live.context);
  window.__lumenInstallLiveShortcutCloud();
  assert.equal(jsx.jsx, installedJsx, "repeated injection does not stack hooks");

  // A controller UI renderer can snapshot React before Lumen attaches and
  // restore that snapshot after its temporary JSX probe, on every navigation.
  const probe = () => null;
  jsx.jsx = jsx.jsxs = probe;
  assert.equal(jsx.jsx, probe, "other renderers can install their temporary builder");
  jsx.jsx = nativeJsx;
  jsx.jsxs = nativeJsx;
  assert.equal(jsx.jsx, installedJsx, "restoring stock JSX keeps the live shortcut slots mounted");
  assert.equal(jsx.jsxs, nativeJsx);
  jsx.jsx = installedJsx;
  assert.equal(jsx.jsx, installedJsx, "restoring a post-attach snapshot does not stack adapters");

  const onFocus = () => {};
  const playbarProps = (state, extra) => ({ overview: shortcut, onFocus,
    details: Object.freeze({ ...details, eCloudStatus: cloudStates[state], ...extra }) });
  const stockContent = nativeJsx(stockShortcut, { appId: details.unAppID });
  const shortcutPage = Object.freeze({ route: shortcutRoute(), link: shortcutRoute(appid), content: stockContent });
  const otherPage = Object.freeze({ route: "/controller", content: nativeJsx("div", {}) });
  const pageProps = Object.freeze({ className: appClass, pages: Object.freeze([shortcutPage, otherPage]) });
  const gamepad = jsx.jsx(stockGamepad, playbarProps("in"), "gamepad-key");
  const desktop = jsx.jsx(stockDesktop, playbarProps("in"));
  assert.equal(gamepad.key, "gamepad-key");
  assert.notEqual(gamepad.type, stockGamepad);
  assert.notEqual(desktop.type, stockDesktop);
  const patchedPage = jsx.jsx(PagedSettings, pageProps);
  const [originalPage, section] = patchedPage.props.pages[0].content.props.children;
  assert.equal(originalPage, stockContent, "keeps the native shortcut page and adds one child in the same route");
  assert.equal(patchedPage.props.pages[1], otherPage);
  assert.equal(pageProps.pages[0], shortcutPage);
  assert.equal(jsx.jsx(PagedSettings, { ...pageProps, className: "general-settings" }).props.pages, pageProps.pages);
  assert.equal(jsx.jsx(PagedSettings, { ...pageProps, pages: [{ ...shortcutPage, link: shortcutRoute(appid + 1) }] })
    .props.pages[0].content, stockContent, "mismatched route and content IDs stay stock");
  for (const stock of [stockGamepad, stockDesktop]) {
    for (const untouched of [
      { ...playbarProps("in", { unAppID: 440 }), overview: game },
      { ...playbarProps("in"), overview: mod },
    ]) assert.equal(jsx.jsx(stock, untouched).type, stock);
    assert.equal(jsx.jsx(stock, playbarProps("in", { bCloudAvailable: false })).type,
      stock === stockGamepad ? gamepad.type : desktop.type, "keep the readiness hook mounted while unavailable");
  }
  function Ot() { return null; }
  assert.equal(jsx.jsx(Ot, playbarProps("in")).type, Ot, "same-name desktop lookalike is not replaced");

  const gpFrame = {}, deskFrame = {}, prefFrame = {};
  const draw = (frame, element) => render(frame, element.type.type, element.props);
  for (const [frame, element] of [[gpFrame, gamepad], [deskFrame, desktop], [prefFrame, section]]) {
    assert.equal(draw(frame, element), null, "bridge readiness is required");
    flush(frame);
  }
  assert.equal(queries.length, 3);
  for (const entry of queries.splice(0)) {
    assert.deepEqual(JSON.parse(entry.args.json), { login: "player", appid });
    reply(entry, window);
  }
  await Promise.resolve();
  const gamepadRow = draw(gpFrame, gamepad);
  assert.equal(gamepadRow.props.className, "native-gamepad");
  assert.equal(gamepadRow.props.onFocus, onFocus);
  gamepadRow.props.onActivate();
  const container = draw(deskFrame, desktop);
  assert.equal(container.props.className, "native-desktop");
  const [status] = container.props.children;
  const desktopStatus = status.type(status.props);
  desktopStatus.props.on_click();
  assert.equal(dialogs.length, 2);
  for (const dialog of dialogs.splice(0)) {
    assert.equal(dialog.kind, "conflict");
    assert.equal(dialog.owner, localWindow);
    assert.equal(dialog.props.appid, details.unAppID);
    dialog.props.keepLocal();
    dialog.props.keepRemote();
  }
  const outOfSync = draw(gpFrame, jsx.jsx(stockGamepad, playbarProps("Kh")));
  outOfSync.props.onActivate();
  const desktopError = draw(deskFrame, jsx.jsx(stockDesktop, playbarProps("Kh"))).props.children[0];
  desktopError.type(desktopError.props).props.on_click();
  assert.equal(dialogs.length, 2);
  for (const dialog of dialogs.splice(0)) {
    assert.equal(dialog.kind, "retry");
    assert.equal(dialog.owner, localWindow);
    assert.equal(dialog.props.appid, details.unAppID);
    dialog.props.onOK();
  }
  for (const [state, percent, label] of [
    ["Wq", undefined, "Checking"],
    ["A1", 32, "DownloadingPercent 32"],
    ["A1", 72, "DownloadingPercent 72"],
    ["b6", 83, "UploadingPercent 83"],
    ["os", undefined, "Synchronized"],
  ]) {
    const props = playbarProps(state, { nCloudProgressPercent: percent });
    const gp = jsx.jsx(stockGamepad, props, gamepad.key), desk = jsx.jsx(stockDesktop, props);
    assert.equal(gp.type, gamepad.type, "native updates don't remount the readiness adapter");
    assert.equal(desk.type, desktop.type);
    assert.equal(gp.props.details, props.details);
    assert.equal(desk.props.details, props.details);
    const row = draw(gpFrame, gp);
    const [slot] = draw(deskFrame, desk).props.children;
    const status = slot.type(slot.props);
    const expected = "#AppDetails_CloudStatus_" + label;
    assert.equal(row.props.children[1].props.children[1].props.children, expected);
    assert.equal(status.props.children, expected);
    assert.equal(row.props.focusable, false);
    assert.equal(status.props.on_click, undefined);
  }
  for (const [frame, type] of [[gpFrame, stockGamepad], [deskFrame, stockDesktop]]) {
    for (const flag of ["bCloudEnabledForApp", "bCloudEnabledForAccount", "bHasAnyLocalContent"]) {
      assert.equal(draw(frame, jsx.jsx(type, playbarProps("in", { [flag]: false }))), null);
    }
  }
  const propertyGroup = () => {
    const cloud = draw(prefFrame, section).props.children;
    return cloud.type(cloud.props);
  };
  assert.equal(propertyGroup().props.children[2].props.children[0].props.checked, true);
  window.appDetailsStore.AppDetailsChanged({ ...details, bCloudEnabledForApp: false });
  const toggle = propertyGroup().props.children[2].props.children[0];
  assert.equal(toggle.type, "native-toggle");
  assert.equal(toggle.props.checked, false);
  toggle.props.onChange();
  const preference = queries.shift();
  assert.equal(preference.fn, "LumenCloudShortcutPreference");
  assert.deepEqual(JSON.parse(preference.args.json), { login: "player", appid, enabled: true });
  assert.deepEqual(nativeCalls.splice(0), [
    ["conflict", details.unAppID, true], ["conflict", details.unAppID, false],
    ["conflict", details.unAppID, true], ["conflict", details.unAppID, false],
    ["retry", details.unAppID], ["retry", details.unAppID], ["toggle", details.unAppID],
  ]);
  globalCloud = false;
  const disabledGroup = propertyGroup();
  assert.equal(disabledGroup.props.children[2], false, "uses Steam's global disable UI, not a toggle");
  disabledGroup.props.children[1].props.onClick();
  assert.deepEqual(dialogs.splice(0), [{ kind: "settings", page: "Cloud" }]);
  window.appDetailsStore.AppDetailsChanged({ ...details, bCloudAvailable: false });
  assert.equal(draw(prefFrame, section), null);
  const poll = tick(2000);
  reply(queries.shift(), window, { ready: false, account: 77, appid });
  await poll;
  assert.equal(draw(gpFrame, gamepad), null, "an explicit negative reply hides the native row");
  for (const frame of [gpFrame, deskFrame, prefFrame]) frame.cleanup();
  assert.equal(tasks.size, 0);

  window.appDetailsStore.AppDetailsChanged(details);
  await testReactivation(live, (owner, props) => {
    const slot = draw(owner, jsx.jsx(stockDesktop, props))?.props.children[0];
    return slot ? slot.type(slot.props) : null;
  });

  for (const kind of ["different-build", "patched-jsx", "frozen-jsx", "sealed-jsx", "csp", "unloaded-chunk"]) {
    const other = setup(kind === "csp" ? { codeGeneration: { strings: false } } : undefined);
    if (kind === "different-build") other.requireSteam.m = { ...factories, 24053: () => {} };
    if (kind === "patched-jsx") {
      const previous = other.jsx.jsx;
      const shim = (...args) => previous(...args);
      shim.toString = () => String(previous);
      other.jsx.jsx = other.jsx.jsxs = shim;
    }
    if (kind === "frozen-jsx") Object.freeze(other.jsx);
    if (kind === "sealed-jsx") Object.seal(other.jsx);
    if (kind === "unloaded-chunk") other.requireSteam.O.j = () => false;
    const before = other.jsx.jsx;
    vm.runInContext(source, other.context);
    other.window.__lumenInstallLiveShortcutCloud();
    assert.equal(other.jsx.jsx, before, `${kind} leaves the JSX runtime alone`);
  }
  console.log("installed Steam cold-attach render check: PASS");
}

async function run() {
  const { context, requireSteam, window, stock } = stageFixtures();
  assert.notEqual(requireSteam.m[89980], stock[89980]);
  assert.notEqual(requireSteam.m[24053], stock[24053]);
  const { gamepad, desktop } = requireSteam(89980);
  const { shortcut: propertiesPage } = requireSteam(24053);
  const gamepadFrame = {}, desktopFrame = {}, propertiesFrame = {};
  const onFocus = () => {};
  const props = { details, onFocus };
  assert.equal(render(gamepadFrame, gamepad, props), null, "unverified shortcut stays hidden");
  assert.equal(render(desktopFrame, desktop, props), null);
  assert.equal(render(propertiesFrame, propertiesPage, { overview, details }).props.children[0], false);
  assert.equal(queries.length, 0, "render makes no requests");
  for (const owner of [gamepadFrame, desktopFrame, propertiesFrame]) flush(owner);
  assert.equal(queries.length, 3);
  for (const entry of queries.splice(0)) {
    assert.deepEqual(JSON.parse(entry.args.json), { login: "player", appid });
    reply(entry, window);
  }
  await Promise.resolve();
  const row = render(gamepadFrame, gamepad, props);
  assert.equal(row.type, "CloudStatusRow");
  assert.equal(row.props.onFocus, onFocus);
  assert.equal(row.props.status, "conflict");
  assert.equal(row.props.progress, 72);
  row.props.onActivate();
  const container = render(desktopFrame, desktop, props);
  assert.equal(container.props.className, "native-desktop");
  const [child] = container.props.children;
  const nativeRow = child.type(child.props);
  nativeRow.keepLocal();
  nativeRow.keepRemote();
  for (const bCloudAvailable of [false, undefined]) {
    const unavailable = { ...details, bCloudAvailable };
    assert.equal(render(gamepadFrame, gamepad, { details: unavailable }), null, "readiness cannot supply native availability");
    assert.equal(render(desktopFrame, desktop, { details: unavailable }), null);
    assert.equal(render(propertiesFrame, propertiesPage, { overview, details: unavailable }).props.children[0], false);
  }
  const nativeDetails = { ...details, bCloudEnabledForApp: false };
  assert.equal(render(gamepadFrame, gamepad, { details: nativeDetails }), null, "honors native per-app opt-out");
  assert.equal(render(desktopFrame, desktop, { details: nativeDetails }), null);
  const [enabledToggle] = render(propertiesFrame, propertiesPage, { overview, details }).props.children;
  assert.equal(enabledToggle.type(enabledToggle.props).checked, true);
  const [toggle] = render(propertiesFrame, propertiesPage, { overview, details: nativeDetails }).props.children;
  const nativeToggle = toggle.type(toggle.props);
  assert.equal(nativeToggle.checked, false);
  nativeToggle.onChange();
  assert.deepEqual(JSON.parse(queries.shift().args.json), { login: "player", appid, enabled: true });
  enabledToggle.type(enabledToggle.props).onChange();
  assert.deepEqual(JSON.parse(queries.shift().args.json), { login: "player", appid, enabled: false });
  assert.deepEqual(nativeCalls.splice(0), [["retry", appid | 0], ["conflict", appid | 0, true],
    ["conflict", appid | 0, false], ["toggle", appid | 0], ["toggle", appid | 0]]);
  for (const flag of ["bCloudEnabledForAccount", "bHasAnyLocalContent"]) {
    assert.equal(render(gamepadFrame, gamepad, { details: { ...details, [flag]: false } }), null);
    assert.equal(render(desktopFrame, desktop, { details: { ...details, [flag]: false } }), null);
  }

  const poll = tick(2000);
  reply(queries.shift(), window, { state: "synced" });
  await poll;
  assert.equal(render(gamepadFrame, gamepad, props), null, "helper status can't keep controls open");
  const nextPoll = tick(2000);
  reply(queries.shift(), window, { ready: true, account: 77, appid: appid + 1 });
  await nextPoll;
  assert.equal(render(desktopFrame, desktop, props), null, "wrong app response revokes readiness");
  window.loginStore.accountName = "other";
  assert.equal(render(propertiesFrame, propertiesPage, { overview, details: nativeDetails }).props.children[0], false,
    "account switch hides even a previously verified toggle");
  window.loginStore.accountName = "player";
  assert.equal(render(propertiesFrame, propertiesPage, { overview, details: { ...nativeDetails, unAppID: appid + 1 } })
    .props.children[0], false, "navigation drops previous readiness before effects run");
  const timedOut = tick(2000);
  const lateReply = queries.shift();
  await tick(1500);
  await timedOut;
  reply(lateReply, window);
  assert.equal(render(propertiesFrame, propertiesPage, { overview, details: nativeDetails }).props.children[0], false,
    "timeout revokes readiness and a late reply cannot restore it");
  for (const owner of [gamepadFrame, desktopFrame, propertiesFrame]) owner.cleanup();
  const modFrame = {}, storeFrame = {};
  overview = mod;
  assert.equal(render(modFrame, gamepad, props), null);
  flush(modFrame);
  overview = game;
  assert.equal(render(storeFrame, gamepad, { details: { ...details, unAppID: 440, bCloudAvailable: false } }).type, "CloudStatusRow");
  flush(storeFrame);
  assert.equal(queries.length, 0, "no readiness requests for mods or normal Steam games");
  assert.equal(tasks.size, 0);

  overview = shortcut;
  const reactivated = stageFixtures();
  const stagedGamepad = reactivated.requireSteam(89980).gamepad;
  await testReactivation(reactivated, (owner, props) => render(owner, stagedGamepad, props));
  const reset = stageFixtures();
  const mounted = {};
  let snapshot;
  reset.window.SteamClient.Apps.RegisterForAppDetails = (_, fn) => {
    snapshot = fn;
    return { unregister() {} };
  };
  render(mounted, reset.requireSteam(89980).gamepad, props);
  flush(mounted);
  const off = { ready: true, account: 77, appid, steam_disabled: true };
  reply(queries.shift(), reset.window, off);
  await Promise.resolve();
  assert.deepEqual(nativeCalls, [], "a cached setting alone cannot toggle Steam");
  snapshot({ ...details, bCloudEnabledForApp: false });
  assert.deepEqual(nativeCalls, [], "never invert a native opt-out");
  reset.window.appDetailsStore.AppDetailsChanged(details);
  const restorePoll = tick(2000);
  reply(queries.shift(), reset.window, off);
  await restorePoll;
  snapshot(details);
  snapshot(details);
  assert.deepEqual(nativeCalls.splice(0), [["toggle", details.unAppID]], "restore a forgotten explicit opt-out once");
  mounted.cleanup();
  const lateBridge = stageFixtures();
  delete lateBridge.window.loginStore;
  delete lateBridge.window.__lumenKey;
  const lateGamepad = lateBridge.requireSteam(89980).gamepad, lateFrame = {};
  assert.equal(render(lateFrame, lateGamepad, props), null);
  flush(lateFrame);
  assert.equal(queries.length, 0, "no query before login exists");
  lateBridge.window.loginStore = { accountName: "player" };
  await tick(2000);
  assert.equal(queries.length, 0, "no query before CDP publishes the bridge token");
  lateBridge.window.__lumenKey = "test-key";
  const latePoll = tick(2000);
  reply(queries.shift(), lateBridge.window);
  await latePoll;
  assert.equal(render(lateFrame, lateGamepad, props).type, "CloudStatusRow", "recovers without another render during boot");
  lateFrame.cleanup();

  for (const location of ["https://steamloopback.host/store/", "https://other.invalid/routes/library/home"]) {
    const unrelated = harness();
    unrelated.window.location = new URL(location);
    vm.runInContext(source, unrelated.context);
    assert.equal(unrelated.window.__lumenShortcutCloudStatus, undefined);
  }
  const unsupported = harness({ registered: false });
  const ambiguous = vm.runInContext(`(${playbar.replace("function Ot(ve)", "function Different(ve)")})`, unsupported.context);
  vm.runInContext(source, unsupported.context);
  unsupported.queue().push([[3714], { ...unsupported.stock, 89980: ambiguous }]);
  assert.equal(unsupported.requireSteam.m[89980], ambiguous);
  assert.equal(unsupported.requireSteam.m[24053], unsupported.stock[24053], "an unknown signature leaves both stock factories alone");
  const blocked = stageFixtures({ codeGeneration: { strings: false } });
  assert.deepEqual(blocked.requireSteam.m, blocked.stock, "CSP-like compile failure leaves Steam alone");

  for (const start of [true, false]) {
    const pending = harness({ start, registered: false });
    const nativePush = start && pending.queue().push;
    vm.runInContext(source, pending.context);
    const runtimePush = nativePush || pending.startRuntime();
    await Promise.resolve(); // allow the new-document hook to see Webpack's push hand-off
    const chunks = pending.queue(), other = { ...pending.stock };
    chunks.push([[1234], other]);
    assert.deepEqual(other, pending.stock, "only the sp.js chunk is eligible");
    assert.equal(tasks.size, 0, "a delayed chunk needs no polling or expiry timer");
    chunks.push([[3714], { ...pending.stock }, (loader) => {
      assert.notEqual(loader.m[89980], pending.stock[89980], "patches before a chunk can instantiate its factories");
      assert.notEqual(loader.m[24053], pending.stock[24053]);
      assert.equal(typeof loader(89980).desktop, "function");
    }]);
    assert.equal(chunks.push, runtimePush, "restores native push once sp.js registers");
  }
  const queued = harness({ start: false, registered: false });
  queued.queue().push([[3714], { ...queued.stock }, (loader) => {
    assert.notEqual(loader.m[89980], queued.stock[89980], "stages a queued sp.js before Webpack drains its queue");
  }]);
  vm.runInContext(source, queued.context);
  queued.startRuntime();

  const cached = harness();
  const alreadyInUse = cached.requireSteam(89980);
  vm.runInContext(source, cached.context);
  assert.equal(cached.requireSteam(89980), alreadyInUse, "does not evict instantiated Steam modules");
  cached.window.__lumenInstallLiveShortcutCloud();
  assert.deepEqual(cached.requireSteam.m, cached.stock, "a late attach never rewrites registered factories");
  assert.equal(alreadyInUse.gamepad(props), null, "an unknown build is not retrofitted");

  for (const foreignFrame of [false, true]) {
    const foreign = harness();
    if (foreignFrame) foreign.window.top = {};
    else foreign.window.location = new URL("https://store.steampowered.com/index.html");
    vm.runInContext(source, foreign.context);
    assert.equal(foreign.window.__lumenResolveShortcutCloud, undefined);
    assert.equal(foreign.window.__lumenInstallLiveShortcutCloud, undefined);
    assert.deepEqual(foreign.requireSteam.m, foreign.stock, "preload is inert outside the Steam top document");
  }

  if (process.argv[2]) {
    const [ids, factories, runtime] = captureChunk(process.argv[2]);
    assert.deepEqual([...ids], [3714]);
    assert.equal(runtime, undefined, "sp.js just registers factories; the startup entry runs from library.js");
    const store = String(factories[32558]);
    assert.match(store, /window\.appDetailsStore=/);
    assert.match(store, /SteamClient\.Apps\.RegisterForAppDetails\(\w+,this\.AppDetailsChanged\)/);
    const installed = harness({ registered: false });
    vm.runInContext(source, installed.context);
    installed.queue().push([ids, { ...factories }]);
    const changed = Object.keys(factories).filter((id) => installed.requireSteam.m[id] !== factories[id]);
    assert.deepEqual(changed, ["24053", "89980"], "matches and compiles both installed SteamRT64 factories");
    console.log("installed Steam factory signature check: PASS");
    const steamUI = path.dirname(process.argv[2]);
    const html = fs.readFileSync(path.join(steamUI, "index.html"), "utf8");
    const [, jsPath] = html.match(/src="\/(libraries\/[^\"]+\.js)"/);
    const [, libraries] = captureChunk(path.join(steamUI, jsPath));
    await testInstalledColdAttach(factories, libraries);
  }
  console.log("test_shortcut_cloud_status: ALL PASS");
}
run().catch((e) => { console.error(e); process.exitCode = 1; });
