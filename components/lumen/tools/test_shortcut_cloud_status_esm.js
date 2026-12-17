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
const rowSource = "function RJn(e){let t=fi()?.ownerWindow??window,n=m9.GetAppOverviewByAppID(e.details.unAppID);" +
  "if(!n||n.BIsModOrShortcut())return null;let r=e.details.eCloudStatus,i=e.details.nCloudProgressPercent," +
  "a=oW(r),o=r==9||r==10||r==5||r==8,s=r==9,c=r==10,l=()=>{s?MJn(e.details.unAppID,t):c?PJn(e.details.unAppID,t)" +
  ":NJn(e.details.unAppID,t)},u=jJn(r);return o?(0,Y.jsx)(sW,{classNames:U(zU,BU,DKn),force_icon:!0,strTooltip:u," +
  "on_click:l,icon:(0,Y.jsx)(ka,{...a}),label:A(`#AppDetails_SectionTitle_CloudStatus`),children:(0,Y.jsx)(PU," +
  "{className:gKn,children:aW(r,i)})}):(0,Y.jsx)(sW,{classNames:U(zU,BU),force_icon:!0,strTooltip:u,icon:(0,Y.jsx)" +
  "(ka,{...a}),label:A(`#AppDetails_SectionTitle_CloudStatus`),children:aW(r,i)})}";
const gamepadClass = "FxbXgQP6ze4-";

function fingerprint(text) {
  let hash = 0x811c9dc5;
  for (let i = 0; i < text.length; ++i) hash = Math.imul(hash ^ text.charCodeAt(i), 0x01000193);
  return hash >>> 0;
}
assert.equal(fingerprint(makeSource), 0xf7637d19, "JSX builder fixture matches the pinned source");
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
  const store = new Map();
  const overview = options.overview ?? overviewOf("shortcut");
  const appStore = { GetAppOverviewByAppID: (id) => (id === baseDetails.unAppID ? overview : null) };
  let stored = options.details ?? baseDetails;
  const appDetailsStore = {
    GetAppDetails: (id) => (id === stored.unAppID ? stored : null),
    AppDetailsChanged: (next) => { stored = next; },
  };
  const window = {
    location: new URL("https://steamloopback.host/routes/library/home"),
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
    window, URL, queueMicrotask, Symbol,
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
  return { window, React, make, exportsJsx, queries, nativeCalls, tasks, tick, install, overview,
    setDetails: (next) => { stored = next; }, store };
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
    const fi = () => ({ ownerWindow: {} }), m9 = appStore, Y = { jsx: make };
    const oW = (r) => ({ status: r }), aW = (r, i) => "status:" + r + ":" + i, U = (...a) => a.join(" ");
    const zU = "a", BU = "b", DKn = "c", gKn = "d", sW = "sW", PU = "PU", ka = "ka";
    const MJn = () => log("conflict"), PJn = () => log("pending"), NJn = () => log("retry"), jJn = (r) => "tip" + r;
    const A = (t) => t;
    return ${rowSource};
  `)((entry) => calls.push(entry), env.window.appStore, (type, props, key) => ({ type, props, key }));
  return { RJn: fixture, calls };
}

async function testDesktopRow() {
  const env = await setup();
  await env.install();
  const { RJn } = await stockRow(env);
  assert.equal(RJn.name, "RJn");
  const props = { details: baseDetails, overview: env.overview };
  const element = env.exportsJsx.jsx(RJn, props, "row");
  assert.equal(element.key, "row");
  assert.notEqual(element.type, RJn, "shortcut rows go through the wrapper");
  assert.equal(element.props.lumenStock, RJn);
  const view = await mount(env, element.type, element.props);
  assert.equal(view.first, null, "hidden before Lumen readiness");
  assert.equal(view.draw().type, "sW", "stock markup renders once ready");
  assert.equal(Object.hasOwn(env.overview, "BIsModOrShortcut"), false, "overview is restored after the render");
  assert.equal(env.overview.BIsModOrShortcut(), true);

  env.setDetails({ ...baseDetails, bCloudAvailable: false });
  assert.equal(env.React.render(view.owner, element.type, { ...element.props,
    details: { ...baseDetails, bCloudAvailable: false } }), null, "needs Steam's availability flag");

  // Games and mods keep the stock component.
  for (const kind of ["game", "mod"]) {
    const other = await setup({ overview: overviewOf(kind) });
    await other.install();
    const stockElement = other.exportsJsx.jsx(RJn, { details: baseDetails, overview: other.overview });
    assert.equal(stockElement.type, RJn, `${kind} untouched`);
  }
  // A look-alike without the pinned source is not adapted.
  function RJnFake(e) { return e; }
  Object.defineProperty(RJnFake, "name", { value: "RJn" });
  assert.equal(env.exportsJsx.jsx(RJnFake, props).type, RJnFake);
  assert.deepEqual(env.nativeCalls, []);
}

async function testSpoofSafety() {
  const env = await setup();
  await env.install();
  const { RJn } = await stockRow(env);
  const element = env.exportsJsx.jsx(RJn, { details: baseDetails });
  // Frozen overviews cannot be adapted: fail closed.
  const frozen = await setup({ overview: Object.freeze(overviewOf("shortcut")) });
  await frozen.install();
  const frozenElement = frozen.exportsJsx.jsx(RJn, { details: baseDetails });
  const view = await mount(frozen, frozenElement.type, frozenElement.props);
  assert.equal(view.draw(), null);
  // A throwing stock renderer still restores the overview.
  const boom = Object.assign(function RJn2() { throw new Error("stock"); }, {});
  const throwing = element.type;
  const owner = env.React.owner();
  assert.throws(() => env.React.render(owner, throwing, { details: baseDetails, lumenStock: boom }), /stock/);
  assert.equal(Object.hasOwn(env.overview, "BIsModOrShortcut"), false);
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
  const view = await mount(env, wrapped.type, wrapped.props);
  assert.equal(view.first, null);
  assert.equal(view.draw().type, "row");
  assert.equal(spoofed, false, "stock render sees a non-shortcut overview");
  assert.equal(env.overview.BIsModOrShortcut(), true);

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
  const row = main.slice(main.indexOf("function RJn(e)"), main.indexOf("function zJn(e)"));
  assert.equal(fingerprint(row), 0x3abfdae0, "desktop row source");
  assert.equal(row, rowSource, "fixture is the installed source");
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
  console.log("installed Steam ES-module bundle pins: PASS");
}

(async () => {
  await testFailClosed();
  await testHookLifecycle();
  await testDesktopRow();
  await testSpoofSafety();
  await testGamepadRow();
  await testPropertiesToggle();
  if (process.argv[2]) testBundle(process.argv[2]);
  console.log("shortcut cloud status (ES-module client): PASS");
})().catch((error) => { console.error(error); process.exit(1); });
