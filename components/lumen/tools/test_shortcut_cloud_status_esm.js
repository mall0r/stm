// Run: node --experimental-vm-modules tools/test_shortcut_cloud_status_esm.js [path/to/Steam/steamui]
// Models the Vite/ES-module Steam client (library.js contenthash U-QAYmgs): no webpack loader,
// one private-binding module, React's JSX builder as the only reachable hook point.
// The optional steamui argument checks every pin against the installed bundle.
"use strict";
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const source = fs.readFileSync(path.join(__dirname, "../lua/shortcut-cloud-status.js"), "utf8");

const appid = 0xf0000001;
const memo = Symbol.for("react.memo");
const makeSource = "function r(e,n,r){var i=null;if(r!==void 0&&(i=``+r),n.key!==void 0&&(i=``+n.key),`key`in n)" +
  "for(var a in r={},n)a!==`key`&&(r[a]=n[a]);else r=n;return n=r.ref,{$$typeof:t,type:e,key:i," +
  "ref:n===void 0?null:n,props:r}}";
const barSource = "function LJn(e){return!e.details.bCloudEnabledForApp||!e.details.bCloudEnabledForAccount||!e.details.bHasAnyLocalContent?null:" +
  "(0,Y.jsxs)(`div`,{className:TKn,children:[(0,Y.jsx)(RJn,{...e}),cW(3),cW(4),cW(6),cW(7)]})}";
const rowSource = "function RJn(e){let t=fi()?.ownerWindow??window,n=m9.GetAppOverviewByAppID(e.details.unAppID);" +
  "if(!n||n.BIsModOrShortcut())return null;let r=e.details.eCloudStatus,i=e.details.nCloudProgressPercent," +
  "a=oW(r),o=r==9||r==10||r==5||r==8,s=r==9,c=r==10,l=()=>{s?MJn(e.details.unAppID,t):c?PJn(e.details.unAppID,t)" +
  ":NJn(e.details.unAppID,t)},u=jJn(r);return o?(0,Y.jsx)(sW,{classNames:U(zU,BU,DKn),force_icon:!0,strTooltip:u," +
  "on_click:l,icon:(0,Y.jsx)(ka,{...a}),label:A(`#AppDetails_SectionTitle_CloudStatus`),children:(0,Y.jsx)(PU," +
  "{className:gKn,children:aW(r,i)})}):(0,Y.jsx)(sW,{classNames:U(zU,BU),force_icon:!0,strTooltip:u,icon:(0,Y.jsx)" +
  "(ka,{...a}),label:A(`#AppDetails_SectionTitle_CloudStatus`),children:aW(r,i)})}";
const gamepadClass = "FxbXgQP6ze4-";
const activityClass = "DX26wbzR1iU-";

function fingerprint(text) {
  let hash = 0x811c9dc5;
  for (let i = 0; i < text.length; ++i) hash = Math.imul(hash ^ text.charCodeAt(i), 0x01000193);
  return hash >>> 0;
}
assert.equal(fingerprint(makeSource), 0xf7637d19, "JSX builder fixture matches the pinned source");
assert.equal(fingerprint(barSource), 0x42b9d33b, "desktop container fixture matches the pinned source");
assert.equal(fingerprint(rowSource), 0x3abfdae0, "row fixture matches the pinned source");

function overviewOf(kind) {
  const target = { kind };
  Object.setPrototypeOf(target, {
    BIsShortcut() { return this.kind === "shortcut"; },
    BIsModOrShortcut() { return this.kind !== "game"; },
  });
  return target;
}
const baseDetails = { unAppID: appid | 0, bCloudAvailable: true, bCloudEnabledForApp: true,
  bCloudEnabledForAccount: true, bHasAnyLocalContent: true, eCloudStatus: 3, nCloudProgressPercent: 0,
  strDisplayName: "My Game" };

function createReact() {
  let owner, index;
  return {
    useState(initial) {
      const i = index++, hook = owner.hooks[i] ??= { value: initial };
      return [hook.value, (value) => { hook.value = typeof value === "function" ? value(hook.value) : value; owner.dirty = true; }];
    },
    useEffect(effect, deps) {
      const i = index++, hook = owner.hooks[i] ??= {};
      if (hook.deps && deps.every((dep, k) => Object.is(dep, hook.deps[k]))) return;
      hook.deps = deps;
      owner.pending.push(() => { hook.cleanup?.(); hook.cleanup = effect(); });
    },
    render(o, component, props) { owner = o; index = 0; return component(props); },
    flush(o) { for (const run of o.pending.splice(0)) run(); },
    owner() { return { hooks: [], pending: [] }; },
  };
}

async function setup(options = {}) {
  const queries = [], nativeCalls = [], tasks = new Map();
  let timerID = 0;
  const exportsJsx = {};
  const trans = Symbol.for("react.transitional.element");
  const make = new Function("t", `return (${options.makeSource ?? makeSource});`)(trans);
  exportsJsx.jsx = options.sameBuilder === false ? () => null : make;
  exportsJsx.jsxs = options.sameBuilder === false ? () => null : make;
  const React = createReact();
  globalThis.__lumenTestJsx = exportsJsx;
  globalThis.__lumenTestReact = options.react === false ? {} : React;
  const jsxModule = await import("data:text/javascript,export const t=()=>globalThis.__lumenTestJsx");
  const sharedModule = await import("data:text/javascript,export const eo=()=>globalThis.__lumenTestReact");
  const sharedText = options.alias === false ? "export{a as b,c as d}" : "export{a as b,require_react as eo,c as d}";
  const navigation = new EventTarget();
  const history = { entries: [], location: { pathname: "/library/home" } };
  let now = 0;
  const overview = options.overview ?? overviewOf("shortcut");
  const appStore = { GetAppOverviewByAppID: (id) => (id === baseDetails.unAppID ? overview : null) };
  let stored = options.details ?? baseDetails;
  const appDetailsStore = {
    GetAppDetails: (id) => (id === stored.unAppID ? stored : null),
    AppDetailsChanged: (next) => { stored = next; },
  };
  const window = {
    location: new URL("https://steamloopback.host/routes/library/home"),
    navigation, history: { state: {} }, tempNavStore: { m_history: history },
    loginStore: { accountName: "player" }, appStore, appDetailsStore,
    LocalizationManager: { LocalizeString: (token) => (token === "#AppProperties_EnableSteamCloud" ?
      "Enable Steam Cloud synchronization for %1$s" : undefined) },
    document: { querySelectorAll: () => (options.library === false ? [] :
      [{ src: "https://steamloopback.host/library.js?contenthash=U-QAYmgs" }]) },
    fetch: async () => ({ text: async () => sharedText }),
    __lumenKey: "test-key",
    __lumenSend(raw) { queries.push(JSON.parse(raw)); },
    SteamClient: { Apps: { ToggleAppSteamCloudEnabled: (id) => nativeCalls.push(["toggle", id]) } },
  };
  window.top = window;
  const modules = new Map([
    ["https://steamloopback.host/chunk~9302435e81.js?contenthash=DpC9ZrAj", jsxModule],
    ["https://steamloopback.host/chunk~3126832f23.js?contenthash=CGzBZlWe", sharedModule],
  ]);
  const context = vm.createContext({
    window, URL, queueMicrotask, Symbol, Date: { now: () => now },
    setTimeout: (fn, delay) => { tasks.set(++timerID, { fn, delay }); return timerID; },
    clearTimeout: (id) => tasks.delete(id),
  });
  window.SteamClient.Apps.RegisterForAppDetails = undefined;
  new vm.Script(source, {
    importModuleDynamically: async (specifier) => {
      const loaded = modules.get(specifier);
      if (!loaded) throw new Error(`unexpected import ${specifier}`);
      return loaded;
    },
  }).runInContext(context);
  const tick = async (delay) => {
    const [id, task] = [...tasks].find(([, entry]) => entry.delay === delay);
    tasks.delete(id);
    await task.fn();
  };
  const install = async () => {
    window.__lumenInstallLiveShortcutCloud();
    for (let i = 0; i < 20; i++) await new Promise((resolve) => setImmediate(resolve));
  };
  function navigate(path, gamepad = false) {
    if (gamepad) {
      window.tempNavStore.m_history = { location: { pathname: path } };
      window.location.pathname = "/routes" + path;
    } else {
      window.tempNavStore.m_history = history;
      // The observable location can lag behind the history update.
      window.history.state.memoryhistory = { initialIndex: 1, initialEntries: ["/library/home", path] };
    }
    navigation.dispatchEvent(new Event("currententrychange"));
  }
  return { window, React, make, exportsJsx, queries, nativeCalls, tasks, tick, install, overview, navigate,
    setDetails: (next) => { stored = next; }, advance: (ms) => { now += ms; } };
}

function ready(env, payload = { ready: true, account: 77, appid }) {
  const entry = env.queries.shift();
  assert.equal(entry.fn, "LumenCloudShortcutStatus");
  env.window.__lumenResolveShortcutCloud(entry.id, JSON.stringify(payload));
}

// Drives a wrapper component to its verified state.
async function mount(env, component, props) {
  const owner = env.React.owner();
  const draw = () => env.React.render(owner, component, props);
  const first = draw();
  env.React.flush(owner);
  ready(env);
  await Promise.resolve();
  return { owner, draw, first };
}

async function testFailClosed() {
  for (const options of [{ library: false }, { sameBuilder: false }, { alias: false }, { react: false },
    { makeSource: makeSource.replace("var i=null", "var i=0") }]) {
    const env = await setup(options);
    const stock = env.exportsJsx.jsx;
    await env.install();
    assert.equal(env.exportsJsx.jsx, stock, `leaves JSX alone for ${JSON.stringify(Object.keys(options))}`);
  }
  const env = await setup();
  delete env.window.__lumenKey;
  const stock = env.exportsJsx.jsx;
  env.window.__lumenInstallLiveShortcutCloud();
  await new Promise((resolve) => setImmediate(resolve));
  assert.equal(env.exportsJsx.jsx, stock, "no hook before the binding token");
}

async function testHookLifecycle() {
  const env = await setup();
  const stock = env.exportsJsx.jsx;
  await env.install();
  assert.notEqual(env.exportsJsx.jsx, stock);
  assert.equal(env.exportsJsx.jsx, env.exportsJsx.jsxs, "both builders are adapted");
  const element = env.exportsJsx.jsxs("div", { className: "other", children: [] });
  assert.equal(element.type, "div", "unrelated JSX passes through");
  // Notification renderers replace the builder temporarily and restore the stock one.
  const temp = (...args) => ({ temp: true, args });
  const hooked = env.exportsJsx.jsx;
  env.exportsJsx.jsx = temp;
  assert.equal(env.exportsJsx.jsx, temp);
  env.exportsJsx.jsx = stock;
  assert.equal(env.exportsJsx.jsx, hooked, "the stock snapshot maps back to the adapter");
  await env.install();
  assert.equal(env.exportsJsx.jsx, hooked, "idempotent");
}

async function stockRow(env) {
  const calls = [];
  const fixture = new Function("log", "appStore", "make", `
    const fi = () => ({ ownerWindow: {} }), m9 = appStore, Y = { jsx: make, jsxs: make };
    const TKn = "desktop", cW = (n) => n;
    const oW = (r) => ({ status: r }), aW = (r, i) => "status:" + r + ":" + i, U = (...a) => a.join(" ");
    const zU = "a", BU = "b", DKn = "c", gKn = "d", sW = "sW", PU = "PU", ka = "ka";
    const MJn = () => log("conflict"), PJn = () => log("pending"), NJn = () => log("retry"), jJn = (r) => "tip" + r;
    const A = (t) => t;
    ${rowSource}
    return ${barSource};
  `)((entry) => calls.push(entry), env.window.appStore, (type, props, key) => ({ type, props, key }));
  return { LJn: fixture, calls };
}

function desktopRow(bar) {
  const row = bar?.props.children[0];
  return row ? row.type(row.props) : null;
}

async function testDesktopRow() {
  const env = await setup();
  await env.install();
  const { LJn } = await stockRow(env);
  const props = { details: baseDetails, overview: env.overview };
  const element = env.exportsJsx.jsx(LJn, props, "bar");
  assert.equal(element.key, "bar");
  assert.notEqual(element.type, LJn, "shortcut containers go through the wrapper");
  assert.equal(element.props.lumenStock, LJn);
  const view = await mount(env, element.type, element.props);
  assert.equal(desktopRow(view.first), null, "hidden before Lumen readiness");
  const bar = view.draw();
  assert.equal(desktopRow(bar).type, "sW", "stock markup renders once ready");
  assert.deepEqual(Array.from(bar.props.children.slice(1)), [3, 4, 6, 7], "stock siblings are preserved");
  assert.equal(Object.hasOwn(env.overview, "BIsModOrShortcut"), false, "overview is restored after the render");
  assert.equal(env.overview.BIsModOrShortcut(), true);

  env.setDetails({ ...baseDetails, bCloudAvailable: false });
  assert.equal(desktopRow(env.React.render(view.owner, element.type, { ...element.props,
    details: { ...baseDetails, bCloudAvailable: false } })), null, "needs Steam's availability flag");
  for (const flag of ["bCloudEnabledForApp", "bCloudEnabledForAccount", "bHasAnyLocalContent"]) {
    assert.equal(env.React.render(view.owner, element.type, { ...element.props,
      details: { ...baseDetails, [flag]: false } }), null, `stock container still requires ${flag}`);
  }

  // Games and mods keep the stock component.
  for (const kind of ["game", "mod"]) {
    const other = await setup({ overview: overviewOf(kind) });
    await other.install();
    other.navigate(`/library/app/${baseDetails.unAppID}`);
    assert.equal(other.queries.length, 0, `no ${kind} preflight`);
    const stockElement = other.exportsJsx.jsx(LJn, { details: baseDetails, overview: other.overview });
    assert.equal(stockElement.type, LJn, `${kind} untouched`);
  }
  // A look-alike without the pinned source is not adapted.
  const fake = function LJn(e) { return e; };
  assert.equal(env.exportsJsx.jsx(fake, props).type, fake);
  assert.deepEqual(env.nativeCalls, []);
}

function activityBar(env, details, LJn) {
  const { jsx, jsxs } = env.exportsJsx;
  const props = { details, overview: env.overview };
  const children = Object.freeze([false, false, LJn ? jsx(LJn, props, "cloud") : false, false,
    jsx(class lW {}, { ...props, bIsApplicationOrTool: false }),
    jsx(class dW {}, { ...props, bIsApplicationOrTool: false }, "time"), false,
    jsx("actions", props), jsx("controller", { overview: env.overview })]);
  return jsxs("div", { className: activityClass, children }, "activity");
}

function viewOf(env, element) {
  const owner = env.React.owner();
  return {
    draw: () => env.React.render(owner, element.type, element.props),
    flush: () => env.React.flush(owner),
    unmount: () => { for (const hook of owner.hooks) hook.cleanup?.(); },
  };
}

async function testActivityWithoutSaves() {
  const details = Object.freeze({ ...baseDetails, nPlaytimeForever: 0, rtLastTimePlayed: 0,
    bCloudAvailable: false, bCloudEnabledForApp: false, bCloudEnabledForAccount: false, bHasAnyLocalContent: false });
  const env = await setup({ details });
  env.window.SteamClient.Apps.RegisterForAppDetails = (id) => env.nativeCalls.push(["snapshot", id]);
  await env.install();
  const { LJn } = await stockRow(env);
  const status = { ready: false, account: 77, appid, minutes: 125, last_played: 1800000000, steam_disabled: true };
  env.navigate(`/library/app/${details.unAppID}`);
  ready(env, status);
  await Promise.resolve();

  const element = activityBar(env, details, LJn), original = element.props.children;
  assert.equal(element.key, "activity");
  const strip = viewOf(env, element), cloud = viewOf(env, original[2]);
  const first = strip.draw();
  assert.equal(first.type, "div");
  assert.equal(first.props.className, activityClass);
  for (const [i, child] of first.props.children.entries()) {
    if (i !== 4 && i !== 5) { assert.equal(child, original[i]); continue; }
    assert.equal(child.type, original[i].type);
    assert.equal(child.key, original[i].key);
    assert.equal(child.props.bIsApplicationOrTool, false);
    assert.equal(child.props.overview, env.overview);
    assert.equal(original[i].props.details, details);
    assert.notEqual(child.props.details, details);
    assert.deepEqual({ ...child.props.details }, { ...details, nPlaytimeForever: 125, rtLastTimePlayed: 1800000000 });
  }
  assert.equal(cloud.draw(), null);
  cloud.flush();
  strip.flush();
  await Promise.resolve();
  assert.equal(strip.draw().props.children[4].props.details.nPlaytimeForever, 125);
  assert.equal(env.queries.length, 0, "both components consume the single preflight even without saves");
  assert.deepEqual([...env.tasks.values()].map((t) => t.delay), [250]);
  const retry = env.tick(250);
  ready(env, { ...status, minutes: 126 });
  await retry;
  assert.equal(strip.draw().props.children[5].props.details.nPlaytimeForever, 126, "activity updates while ready stays false");
  assert.deepEqual([...env.tasks.values()].map((t) => t.delay), [2000]);
  assert.equal(env.window.appDetailsStore.GetAppDetails(details.unAppID), details);
  assert.deepEqual(env.nativeCalls, [], "activity alone cannot refresh or change Cloud");
  strip.unmount();
  assert.equal(env.tasks.size, 1);
  cloud.unmount();
  assert.equal(env.tasks.size, 0, "the last view cancels the shared poll");
}

async function testActivityAndCloud() {
  const details = Object.freeze({ ...baseDetails, nPlaytimeForever: 50, rtLastTimePlayed: 1700000000 });
  const env = await setup({ details });
  await env.install();
  const { LJn } = await stockRow(env);
  env.navigate(`/library/app/${details.unAppID}`);
  const element = activityBar(env, details, LJn), original = element.props.children;
  const strip = viewOf(env, element), cloud = viewOf(env, original[2]);
  const time = () => strip.draw().props.children[5].props.details;
  assert.equal(time(), details);
  assert.equal(desktopRow(cloud.draw()), null);
  strip.flush();
  cloud.flush();
  assert.equal(env.queries.length, 1, "both views join the pending entry check");
  const status = { ready: true, account: 77, appid };
  ready(env, { ...status, ready: false, minutes: 60 });
  await Promise.resolve();
  assert.equal(time().nPlaytimeForever, 60);
  assert.equal(time().rtLastTimePlayed, details.rtLastTimePlayed);
  assert.equal(desktopRow(cloud.draw()), null, "minutes cannot authorize Cloud even when all native flags are on");
  async function poll(delay, fields) {
    const pending = env.tick(delay);
    assert.equal(env.queries.length, 1);
    ready(env, { ...status, ...fields });
    await pending;
  }
  await poll(250, { minutes: 10, last_played: 1800000000 });
  assert.equal(time().nPlaytimeForever, 50, "native total wins independently");
  assert.equal(time().rtLastTimePlayed, 1800000000);
  assert.equal(desktopRow(cloud.draw()).type, "sW");
  assert.equal(original[2].props.details, details, "the Cloud bar keeps the original details");
  await poll(2000, { minutes: 70, last_played: 1600000000 });
  assert.equal(time().nPlaytimeForever, 70);
  assert.equal(time().rtLastTimePlayed, 1700000000, "native date wins independently");
  await poll(2000, { minutes: 49, last_played: 1700000000 });
  assert.equal(strip.draw().props.children, original, "no projection if neither value improves");
  await poll(2000, { minutes: -1, last_played: 0xffffffff });
  assert.equal(time().nPlaytimeForever, 50);
  assert.equal(time().rtLastTimePlayed, 0xffffffff, "last played is an independent unsigned field");
  await poll(2000, { minutes: 50.5, last_played: 0x100000000 });
  assert.equal(time(), details);
  await poll(2000, { minutes: "123", last_played: "1900000000" });
  assert.equal(time(), details);
  assert.equal(desktopRow(cloud.draw()).type, "sW", "invalid optional fields do not break readiness");
  await poll(2000, { ready: false, minutes: 90 });
  assert.equal(desktopRow(cloud.draw()), null);
  assert.equal(time().nPlaytimeForever, 90);
  strip.flush();
  cloud.flush();
  assert.equal(env.queries.length, 0, "rendering never starts a query");
}

async function testLateBarLogin() {
  const env = await setup();
  await env.install();
  const { LJn } = await stockRow(env);
  env.window.loginStore.accountName = "";
  delete env.window.__lumenKey;
  const element = activityBar(env, baseDetails, LJn);
  const strip = viewOf(env, element), cloud = viewOf(env, element.props.children[2]);
  strip.draw(); cloud.draw();
  strip.flush(); cloud.flush();
  assert.deepEqual([...env.tasks.values()].map((t) => t.delay), [250], "one recovery timer before login");
  env.window.loginStore.accountName = "late";
  await env.tick(250);
  assert.equal(env.queries.length, 0, "no query without the binding token");
  env.window.__lumenKey = "late-key";
  strip.draw(); cloud.draw();
  strip.flush(); cloud.flush();
  assert.equal(env.queries.length, 1);
  assert.deepEqual(JSON.parse(env.queries[0].args.json), { login: "late", appid });
  assert.equal(env.queries[0].k, "late-key");
  ready(env, { ready: true, account: 0, appid, minutes: 100 });
  await Promise.resolve();
  assert.equal(strip.draw().props.children[5].props.details, baseDetails, "a numeric local account is mandatory");
  assert.equal(desktopRow(cloud.draw()), null);
}

async function testActivityIdentity() {
  const env = await setup();
  let account = 77;
  env.window.friendStore = { currentUserSteamID: { GetAccountID: () => account } };
  await env.install();
  const strip = viewOf(env, activityBar(env, baseDetails));
  const time = () => strip.draw().props.children[5].props.details;
  const status = { ready: false, account, appid, minutes: 120, last_played: 1800000000 };
  assert.equal(time(), baseDetails);
  strip.flush();
  ready(env, status);
  await Promise.resolve();
  assert.equal(time().nPlaytimeForever, 120, "Gamepad needs no open Cloud tab");
  account = 78;
  assert.equal(time(), baseDetails, "a different active account cannot reuse the reply");
  account = 77;
  env.window.loginStore.accountName = "other";
  assert.equal(time(), baseDetails, "changing login hides verified activity before effects run");
  account = 78;
  strip.flush();
  assert.deepEqual(JSON.parse(env.queries[0].args.json), { login: "other", appid });
  env.window.loginStore.accountName = "third";
  ready(env, { ...status, account });
  await Promise.resolve();
  assert.equal(time(), baseDetails, "a late reply for the old login is ignored");
  strip.flush();
  ready(env, { ...status, account });
  await Promise.resolve();
  assert.equal(time().nPlaytimeForever, 120);
  env.window.__lumenKey = "new-key";
  assert.equal(time(), baseDetails, "rotating the binding invalidates the displayed activity immediately");
  strip.flush();
  assert.equal(env.queries[0].k, "new-key");
  ready(env, { ...status, account, appid: appid + 1 });
  await Promise.resolve();
  assert.equal(time(), baseDetails, "ignore a reply for another app");
  const invalid = [{ account: 77 }, { account: 0x100000000 }, { ready: 1 }];
  for (const [i, bad] of invalid.entries()) {
    const pending = env.tick(i === 0 ? 250 : 2000);
    ready(env, { ...status, account, ...bad });
    await pending;
    assert.equal(time(), baseDetails, `reject mismatched status ${JSON.stringify(bad)}`);
  }
}

async function testActivityShape() {
  const env = await setup();
  await env.install();
  const { props } = activityBar(env, baseDetails), { children } = props;
  const build = (changes) => env.exportsJsx.jsxs("div", { ...props, ...changes });
  assert.equal(build({ className: "other" }).type, "div");
  assert.equal(build({ children: children.slice(0, 8) }).type, "div");
  const replace = (index, item) => build({ children: children.map((child, i) => i === index ? item : child) });
  assert.equal(replace(2, { type: "other" }).type, "div");
  assert.equal(replace(5, false).type, "div", "leave timed trials alone");
  assert.equal(replace(4, env.make("other", { details: { ...baseDetails } })).type, "div");
  assert.equal(env.exportsJsx.jsxs("span", props).type, "span");
  env.window.appStore.GetAppOverviewByAppID = () => env.overview;
  for (const unAppID of [440, -0x80000001, 0x100000000, appid + 0.5, String(appid)]) {
    assert.equal(activityBar(env, { ...baseDetails, unAppID }).type, "div", `invalid shortcut id ${unAppID}`);
  }
  for (const kind of ["mod", "game"]) {
    env.window.appStore.GetAppOverviewByAppID = () => overviewOf(kind);
    assert.equal(activityBar(env, baseDetails).type, "div", `${kind} activity is untouched`);
  }
  assert.equal(env.queries.length, 0);
}

async function testPageEntry() {
  const env = await setup();
  await env.install();
  const { LJn } = await stockRow(env);
  const element = env.exportsJsx.jsx(LJn, { details: baseDetails });
  const draw = (owner) => desktopRow(env.React.render(owner, element.type, element.props));
  const path = `/library/app/${baseDetails.unAppID}`;
  env.navigate("/library/app/440");
  env.navigate("/library/home");
  assert.equal(env.queries.length, 0);
  env.navigate(path);
  env.navigate(path); // Steam also rewrites history for focus changes.
  assert.equal(env.queries.length, 1, "one check before the details component mounts");
  assert.deepEqual(JSON.parse(env.queries[0].args.json), { login: "player", appid });
  ready(env);
  await Promise.resolve();
  const owner = env.React.owner();
  assert.equal(draw(owner).type, "sW", "ready during navigation renders with the first native details");
  env.React.flush(owner);
  await Promise.resolve();
  assert.equal(draw(owner).type, "sW", "the effect does not hide the row again");
  assert.equal(env.queries.length, 0, "no second round trip on mount");
  const poll = env.tick(2000);
  ready(env, { ready: false });
  await poll;
  assert.equal(draw(owner), null, "a failed poll revokes the early result");
  assert.equal(draw(env.React.owner()), null, "a remount cannot reuse the consumed reply");

  env.navigate("/library/home");
  env.navigate(path);
  const pending = env.React.owner();
  assert.equal(draw(pending), null, "a slow check cannot be guessed from the native flags");
  env.React.flush(pending);
  assert.equal(env.queries.length, 1, "the mounted row joins an in-flight check");
  ready(env);
  await Promise.resolve();
  assert.equal(draw(pending).type, "sW");
  assert.deepEqual(env.nativeCalls, []);
}

async function testStaleEntry() {
  for (const reason of ["navigation", "account", "binding", "wrong app", "timeout", "expired"]) {
    const env = await setup();
    await env.install();
    const { LJn } = await stockRow(env);
    env.navigate(`/library/app/${baseDetails.unAppID}`);
    if (reason === "navigation") env.navigate("/library/home");
    if (reason === "timeout") await env.tick(1500);
    ready(env, { ready: true, account: 77, appid: reason === "wrong app" ? appid + 1 : appid });
    await Promise.resolve();
    if (reason === "account") env.window.loginStore.accountName = "other";
    if (reason === "binding") env.window.__lumenKey = "other";
    if (reason === "expired") env.advance(501);
    const element = env.exportsJsx.jsx(LJn, { details: baseDetails });
    const owner = env.React.owner();
    assert.equal(desktopRow(env.React.render(owner, element.type, element.props)), null, `reject ${reason}`);
    env.React.flush(owner);
    assert.equal(env.queries.length, 1, `fresh check after ${reason}`);
  }
}

async function testInitialMiss() {
  const env = await setup();
  await env.install();
  const { LJn } = await stockRow(env);
  const element = env.exportsJsx.jsx(LJn, { details: baseDetails });
  const owner = env.React.owner();
  const draw = () => desktopRow(env.React.render(owner, element.type, element.props));
  assert.equal(draw(), null);
  env.React.flush(owner);
  ready(env, { ready: false });
  await Promise.resolve();
  assert.equal(draw(), null);
  const retry = env.tick(250);
  ready(env, { ready: false });
  await retry;
  assert.equal(draw(), null);
  assert.deepEqual([...env.tasks.values()].map((t) => t.delay), [2000], "only one fast retry");
  const poll = env.tick(2000);
  ready(env);
  await poll;
  assert.equal(draw().type, "sW");
}

async function testColdDesktop() {
  const stale = { ...baseDetails, bCloudAvailable: false, bCloudEnabledForApp: false };
  const env = await setup({ details: stale });
  const snapshots = [];
  env.window.SteamClient.Apps.RegisterForAppDetails = (id, cb) => {
    assert.equal(id, stale.unAppID);
    snapshots.push(cb);
    return { unregister() {} };
  };
  await env.install();
  const { LJn } = await stockRow(env);
  const element = env.exportsJsx.jsx(LJn, { details: stale });
  const view = await mount(env, element.type, element.props);
  assert.equal(view.first, null);
  assert.equal(view.draw(), null, "the stock container suppresses the entire row while unavailable");
  assert.equal(snapshots.length, 1, "the check runs even before Steam creates RJn");
  snapshots.shift()(stale);
  const retry = env.tick(250);
  ready(env);
  await retry;
  snapshots.shift()(baseDetails);
  const details = env.window.appDetailsStore.GetAppDetails(stale.unAppID);
  assert.equal(details, baseDetails);
  assert.equal(desktopRow(env.React.render(view.owner, element.type, { ...element.props, details })).type, "sW");
  assert.equal(env.queries.length, 0);
  assert.deepEqual(env.nativeCalls, []);
}

async function testSpoofSafety() {
  const frozen = await setup({ overview: Object.freeze(overviewOf("shortcut")) });
  await frozen.install();
  const { LJn } = await stockRow(frozen);
  const frozenElement = frozen.exportsJsx.jsx(LJn, { details: baseDetails });
  const view = await mount(frozen, frozenElement.type, frozenElement.props);
  assert.equal(desktopRow(view.draw()), null, "a frozen overview fails closed");
}

async function testGamepadRow() {
  const env = await setup();
  await env.install();
  const onFocus = () => {};
  let spoofed = null;
  const inner = (props) => {
    spoofed = props.overview.BIsModOrShortcut();
    return props.overview.BIsModOrShortcut() ? null : { type: "row", props: { onFocus: props.onFocus } };
  };
  const stock = { $$typeof: memo, type: inner };
  const rowProps = { details: baseDetails, overview: env.overview, onFocus };
  const header = { type: "header", props: { onNav: onFocus } };
  const row = { type: stock, props: rowProps, key: null };
  const children = [header, row, { type: "x", props: {} }, { type: "y", props: {} }];
  const container = env.exportsJsx.jsxs("div", { className: gamepadClass, children });
  assert.notEqual(container.props.children[1].type, stock, "details-tab row is wrapped for shortcuts");
  assert.equal(container.props.children[0], header);
  assert.equal(children[1], row, "the original array is not mutated");
  const wrapped = container.props.children[1];
  env.navigate(`/library/app/${baseDetails.unAppID}/tab/0`, true);
  ready(env, { ready: true, account: 77, appid, minutes: 150 });
  await Promise.resolve();
  const strip = viewOf(env, activityBar(env, baseDetails));
  assert.equal(strip.draw().props.children[5].props.details.nPlaytimeForever, 150);
  strip.flush();
  await Promise.resolve();
  const owner = env.React.owner();
  const view = { owner, draw: () => env.React.render(owner, wrapped.type, wrapped.props) };
  assert.equal(view.draw().type, "row", "Big Picture also renders on the first verified frame");
  env.React.flush(owner);
  await Promise.resolve();
  assert.equal(env.queries.length, 0);
  assert.equal(view.draw().type, "row");
  assert.deepEqual([...env.tasks.values()].map((t) => t.delay), [2000], "Gamepad tabs share one poll");
  assert.equal(spoofed, false, "stock render sees a non-shortcut overview");
  assert.equal(env.overview.BIsModOrShortcut(), true);
  const boom = () => { throw new Error("stock"); };
  assert.throws(() => env.React.render(view.owner, wrapped.type, { ...wrapped.props, lumenStock: boom }), /stock/);
  assert.equal(Object.hasOwn(env.overview, "BIsModOrShortcut"), false, "even a throwing render restores the overview");

  // Forward-ref observers and unrelated containers are handled / ignored.
  const fwd = { $$typeof: memo, type: { $$typeof: Symbol.for("react.forward_ref"), render: inner } };
  const fwdContainer = env.exportsJsx.jsxs("div", { className: gamepadClass,
    children: [header, { ...row, type: fwd }, children[2], children[3]] });
  assert.notEqual(fwdContainer.props.children[1].type, fwd);
  const unrelated = env.exportsJsx.jsxs("div", { className: gamepadClass, children: [header, { ...row, props:
    { ...rowProps, onFocus: () => {} } }, children[2], children[3]] });
  assert.equal(unrelated.props.children[1].type, stock, "onNav/onFocus identity is required");
  const otherClass = env.exportsJsx.jsxs("div", { className: "other", children });
  assert.equal(otherClass.props.children[1], row);
  const game = await setup({ overview: overviewOf("game") });
  await game.install();
  const gameContainer = game.exportsJsx.jsxs("div", { className: gamepadClass, children });
  assert.equal(gameContainer.props.children[1], row, "games keep the stock row");
}

async function testPropertiesToggle() {
  const env = await setup();
  await env.install();
  const toggleType = function ToggleStub() {};
  const vr = { type: toggleType, props: { className: "vr", label: "VR", checked: false, onChange() {} }, key: null };
  const overlay = { type: toggleType, props: { label: "Overlay", checked: true, onChange() {} } };
  let rendered = 0;
  const stock = { $$typeof: memo, type: () => {
    rendered++;
    return { type: "Ba", key: null, props: { children: [{ type: "div", props: {} }, { type: "ns", props: { children: overlay } }, vr] } };
  } };
  const content = { type: stock, props: { appId: baseDetails.unAppID }, key: null };
  const shortcutPage = { title: "Shortcut", route: "/app/undefined/properties/shortcut",
    link: `/app/${baseDetails.unAppID}/properties/shortcut`, content };
  const general = { title: "Controller", route: "/app/x/controller", link: "/app/1/controller",
    content: { type: stock, props: { appId: 1 } } };
  const pages = [shortcutPage, general];
  const settings = env.exportsJsx.jsx("PagedSettings", { className: "props", pages, title: "My Game" });
  assert.notEqual(settings.props.pages[0].content.type, stock);
  assert.equal(settings.props.pages[1], general, "other pages are untouched");
  assert.equal(pages[0].content, content, "original page list is not mutated");
  const wrapped = settings.props.pages[0].content;
  const view = await mount(env, wrapped.type, wrapped.props);
  assert.equal(view.first.props.children.length, 3, "no toggle before readiness");
  const page = view.draw();
  assert.equal(page.props.children.length, 4);
  const toggle = page.props.children[2];
  assert.equal(toggle.type, toggleType);
  assert.equal(toggle.props.label, "Enable Steam Cloud synchronization for My Game");
  assert.equal(toggle.props.checked, true);
  assert.equal(toggle.props.disabled, false);
  assert.equal(toggle.props.className, "vr", "stock toggle styling is preserved");
  assert.equal(page.props.children[3], vr);

  toggle.props.onChange(true);
  assert.deepEqual(env.nativeCalls, [["toggle", baseDetails.unAppID]]);
  const preference = env.queries.find((entry) => entry.fn === "LumenCloudShortcutPreference");
  assert.deepEqual(JSON.parse(preference.args.json), { login: "player", appid, enabled: false },
    "an explicit off choice is recorded for the next launch");

  // The page notices Steam flipping the setting even though the stock page didn't re-render.
  env.setDetails({ ...baseDetails, bCloudEnabledForApp: false });
  await env.tick(500);
  assert.equal(view.owner.dirty, true);
  assert.equal(env.React.render(view.owner, wrapped.type, wrapped.props).props.children[2].props.checked, false);

  env.setDetails({ ...baseDetails, bCloudAvailable: false });
  assert.equal(env.React.render(view.owner, wrapped.type, wrapped.props).props.children.length, 3,
    "no toggle without Steam availability");
  env.setDetails({ ...baseDetails, bCloudEnabledForAccount: false });
  const disabled = env.React.render(view.owner, wrapped.type, wrapped.props);
  assert.equal(disabled.props.children[2].props.disabled, true);
  assert.equal(disabled.props.children[2].props.checked, false);
  assert.ok(rendered > 0);

  const game = await setup({ overview: overviewOf("game") });
  await game.install();
  const gamePages = game.exportsJsx.jsx("PagedSettings", { pages: [shortcutPage] });
  assert.equal(gamePages.props.pages[0], shortcutPage, "only real shortcuts are adapted");
  env.window.LocalizationManager.LocalizeString = () => undefined;
  env.setDetails(baseDetails);
  assert.equal(env.React.render(view.owner, wrapped.type, wrapped.props).props.children.length, 3,
    "unlocalized labels are never shown");
}

function testBundle(dir) {
  const read = (name) => fs.readFileSync(path.join(dir, name), "utf8");
  const index = read("index.html");
  assert.ok(index.includes('src="/library.js?contenthash=U-QAYmgs"'), "library.js build pin");
  assert.ok(index.includes('href="/chunk~9302435e81.js?contenthash=DpC9ZrAj"'), "jsx runtime pin");
  assert.ok(index.includes('href="/chunk~3126832f23.js?contenthash=CGzBZlWe"'), "shared chunk pin");
  const jsx = read("chunk~9302435e81.js");
  const make = jsx.slice(jsx.indexOf("function r(e,n,r)"), jsx.indexOf("e.Fragment=n"));
  assert.equal(fingerprint(make), 0xf7637d19, "JSX builder source");
  const shared = read("chunk~3126832f23.js");
  assert.ok(/[{,]require_react as ([A-Za-z_$][\w$]*)/.test(shared), "require_react export alias");
  assert.ok(shared.includes("window.LocalizationManager=LocalizationManager"));
  const main = read("chunk~5ad53110ba.js");
  assert.equal(main.slice(main.indexOf("function LJn(e)"), main.indexOf("function RJn(e)")), barSource,
    "desktop container fixture is the installed source");
  const row = main.slice(main.indexOf("function RJn(e)"), main.indexOf("function zJn(e)"));
  assert.equal(fingerprint(row), 0x3abfdae0, "desktop row source");
  assert.equal(row, rowSource, "fixture is the installed source");
  assert.ok(main.includes(`,qGn=\`${activityClass}\``), "activity container class");
  assert.ok(main.includes("(0,Y.jsxs)(`div`,{className:qGn,children:[o&&(0,Y.jsx)(uW,{...this.props})," +
    "a&&(0,Y.jsx)(BJn,{...this.props}),!this.context?.IN_GAMEPADUI&&(0,Y.jsx)(LJn,{...this.props})," +
    "!a&&(0,Y.jsx)(zJn,{...this.props}),(0,Y.jsx)(lW,{...this.props,bIsApplicationOrTool:e})," +
    "!i&&(0,Y.jsx)(dW,{...this.props,bIsApplicationOrTool:e}),i&&(0,Y.jsx)(fW,{timeLeftMin:r})," +
    "(0,Y.jsx)(AJn,{...this.props,onSeek:this.props.onSeek}),(0,Y.jsx)(WJn,{overview:this.props.overview})]})"),
    "activity strip positions and Gamepad condition");
  assert.ok(main.includes("getLastPlayed(){return this.props.details.rtLastTimePlayed<31536e3||this.props.details.nPlaytimeForever==0"));
  assert.ok(main.includes("var dW=class extends q.Component{render(){return this.props.details.nPlaytimeForever?"));
  assert.ok(main.includes("window.friendStore=Fj") && main.includes("Fj.currentUserSteamID.GetAccountID()"));
  assert.ok(main.includes("className:phn,children:[(0,Y.jsx)(V_r,{...e,onNav:f,ref:a}),(0,Y.jsx)(IJn,{...e,onFocus:f}),"),
    "gamepad details-tab shape");
  assert.ok(main.includes(`,phn=\`${gamepadClass}\``), "gamepad container class");
  assert.ok(main.includes("var IJn=H(function(e){"), "gamepad row is an observer");
  assert.ok(main.includes("Shortcut:e=>`${mk(e)}/shortcut`"), "shortcut route suffix");
  assert.ok(main.includes("link:Z.AppProperties.Shortcut(t),content:(0,Y.jsx)(Oxa,{appId:n.unAppID})"),
    "shortcut Properties page shape");
  assert.ok(main.includes("(0,Y.jsx)(vB,{className:U(fva,a&&`_0-8GW921QBc-`),title:r.display_name,pages:o,showTitle:!0})"));
  assert.ok(main.includes("(0,Y.jsx)(ps,{className:yva,label:A(`#AppProperties_Shortcut_InVR`)"), "stock toggle model");
  assert.ok(main.includes("window.appStore=m9"));
  assert.ok(main.includes("window.tempNavStore=Ek"));
  assert.ok(main.includes("initialEntries:e.entries.map(Ra),initialIndex:e.index"));
  assert.ok(main.includes("window.history.replaceState({...window.history.state??{},memoryhistory:t}"));
  console.log("installed Steam ES-module bundle pins: PASS");
}

(async () => {
  await testFailClosed();
  await testHookLifecycle();
  await testPageEntry();
  await testStaleEntry();
  await testInitialMiss();
  await testActivityWithoutSaves();
  await testActivityAndCloud();
  await testLateBarLogin();
  await testActivityIdentity();
  await testActivityShape();
  await testColdDesktop();
  await testDesktopRow();
  await testSpoofSafety();
  await testGamepadRow();
  await testPropertiesToggle();
  if (process.argv[2]) testBundle(process.argv[2]);
  console.log("shortcut cloud status (ES-module client): PASS");
})().catch((error) => { console.error(error); process.exit(1); });
