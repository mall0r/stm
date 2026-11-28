// test_menu_anchor.js — Lumen must NOT inject the legacy full-moon button into
// Steam's top menubar; instead it must append a native "Lumen" menu item at the
// bottom of Steam's "Games" dropdown ("Games Root Menu" popup) across all UI
// languages, dismiss the popup + open Lumen settings on click, survive late
// rendering / popup creation / React re-renders, and still detect shell
// menubar readiness for maybeWarnSlsNotLoaded().
// Run: node tools/test_menu_anchor.js
"use strict";
const fs = require("fs");
const path = require("path");
const vm = require("vm");

const MENU_DIR = path.join(__dirname, "..", "lua", "menu");
const PARTS = [
  "01-core.js", "02-i18n.js", "03-styles.js", "04-overlay-helpers.js",
  "05-config-tab.js", "06-updates-helpers.js", "07-updates-tab.js",
  "08-about-tab.js", "09-overlay.js", "10-auto-fix-status.js", "10-fixes-menu.js", "12-cloud-tab.js",
  "13-sls-check.js", "11-menubar.js",
];
const SOURCE = PARTS.map((p) => fs.readFileSync(path.join(MENU_DIR, p), "utf8")).join("\n");

// ── minimal DOM with text-node + attribute selector support ─────────────────
class TextNode { constructor(t) { this.data = t == null ? "" : String(t); } }

class El {
  constructor(tag) {
    this.tagName = (tag || "div").toUpperCase();
    this.childNodes = []; // mix of El and TextNode (mirrors real childNodes)
    this.parentElement = null;
    this.id = "";
    this.title = "";
    this.className = "";
    this.style = {};
    this.attributes = {};
    this.classList = { add() {}, remove() {}, toggle() {} };
    this._listeners = {};
  }
  get children() { return this.childNodes.filter((n) => n instanceof El); }
  get firstElementChild() { return this.children[0] || null; }
  get lastElementChild() { const c = this.children; return c[c.length - 1] || null; }
  appendChild(c) {
    if (c.parentElement) c.remove();
    c.parentElement = this;
    this.childNodes.push(c);
    return c;
  }
  appendText(t) { this.childNodes.push(new TextNode(t)); return this; }
  insertBefore(c, ref) {
    if (c.parentElement) c.remove();
    c.parentElement = this;
    const i = this.childNodes.indexOf(ref);
    if (i === -1) this.childNodes.push(c); else this.childNodes.splice(i, 0, c);
    return c;
  }
  remove() {
    if (this.parentElement) {
      const k = this.parentElement.childNodes, i = k.indexOf(this);
      if (i !== -1) k.splice(i, 1);
      this.parentElement = null;
    }
  }
  set textContent(v) { this.childNodes = [new TextNode(v)]; }
  get textContent() {
    return this.childNodes.map((n) => (n instanceof El ? n.textContent : n.data)).join("");
  }
  set innerHTML(v) {}
  contains(el) {
    if (el === this) return true;
    for (const c of this.children) if (c.contains(el)) return true;
    return false;
  }
  get nextSibling() {
    if (!this.parentElement) return null;
    const k = this.parentElement.children, i = k.indexOf(this);
    return i >= 0 && i < k.length - 1 ? k[i + 1] : null;
  }
  addEventListener(t, fn) { (this._listeners[t] = this._listeners[t] || []).push(fn); }
  removeEventListener() {}
  dispatch(type, evt) {
    const e = Object.assign({ preventDefault() {}, stopPropagation() {}, target: this }, evt);
    for (const fn of this._listeners[type] || []) fn(e);
  }
  click() { this.dispatch("click"); }
  setAttribute(name, value) { this.attributes[name] = String(value); }
  getAttribute(name) { return this.attributes[name]; }
  querySelectorAll(sel) { return matchSelector(this, sel); }
}

function walk(node, out) {
  out = out || [];
  for (const c of node.children) { out.push(c); walk(c, out); }
  return out;
}
function findById(node, id) {
  if (node.id === id) return node;
  for (const c of node.children) { const r = findById(c, id); if (r) return r; }
  return null;
}
function matchSelector(root, sel) {
  const all = walk(root);
  if (!sel) return all;
  if (sel.includes('[role="menuitem"]') || sel.includes(".contextMenuItem")) {
    return all.filter((el) =>
      el.getAttribute("role") === "menuitem"
      || el.className.split(/\s+/).includes("contextMenuItem"));
  }
  return all;
}

function makeDocument(root, head, body, title) {
  return {
    title: title || "Steam",
    head, body, documentElement: root,
    querySelectorAll: (sel) => matchSelector(root, sel),
    getElementById: (id) => findById(root, id),
    createElement: (t) => new El(t),
    addEventListener() {}, removeEventListener() {},
  };
}

function buildShell(labels) {
  const root = new El("div");
  const head = new El("div"); root.appendChild(head);
  const body = new El("div"); root.appendChild(body);

  const titlebar = new El("div"); body.appendChild(titlebar);
  const logoLeft = new El("div"); titlebar.appendChild(logoLeft);

  const menubar = new El("div"); titlebar.appendChild(menubar);
  labels.forEach((label, idx) => {
    const wrap = new El("div");
    if (idx === 0) {
      const inner = new El("div");
      inner.appendChild(new El("div"));
      inner.appendText(label);
      wrap.appendChild(inner);
    } else {
      const leaf = new El("div");
      leaf.textContent = label;
      wrap.appendChild(leaf);
    }
    menubar.appendChild(wrap);
  });

  const account = new El("div"); titlebar.appendChild(account);
  const acct = new El("div"); acct.textContent = "Steam"; account.appendChild(acct);

  const ctrls = new El("div"); titlebar.appendChild(ctrls);
  for (let i = 0; i < 3; i++) ctrls.appendChild(new El("div"));

  return { root, head, body, menubar };
}

function buildRootMenuPopup(title, items, opts) {
  opts = opts || {};
  const root = new El("div");
  const head = new El("div"); root.appendChild(head);
  const body = new El("div"); root.appendChild(body);
  const popupTarget = new El("div");
  popupTarget.id = "popup_target";
  body.appendChild(popupTarget);

  const wrapper = new El("div");
  wrapper.className = "PP7LM0Ow1K5qkR8WElLpt visible";
  popupTarget.appendChild(wrapper);

  const menu = new El("div");
  menu.className = "_2EstNjFIIZm_WUSKm5Wt7n";
  wrapper.appendChild(menu);

  for (const label of items) {
    if (label === "---") {
      const hr = new El("hr");
      hr.className = "_2jXHP0742MyApMUVUM8IFn _21GPYlKBCLsHQpTsHw_RL_";
      menu.appendChild(hr);
    } else {
      const item = new El("div");
      item.setAttribute("role", "menuitem");
      item.className = "_2jXHP0742MyApMUVUM8IFn _1n7Wloe5jZ6fSuvV18NNWI contextMenuItem";
      item.textContent = label;
      menu.appendChild(item);
    }
  }

  let hiddenByFiber = 0;
  let hiddenByWindow = 0;
  if (opts.withFiber !== false) {
    wrapper["__reactFiber$test"] = {
      return: {
        memoizedProps: {
          fnOnMenuItemSelected() { hiddenByFiber++; },
          instance: { Hide() { hiddenByFiber++; } },
        },
      },
    };
  }

  const popupObservers = [];
  const doc = makeDocument(root, head, body, title);
  const popup = {
    m_strTitle: title,
    m_element: popupTarget,
    window: {
      document: doc,
      MutationObserver: class {
        constructor(cb) { this.cb = cb; this.disconnected = false; popupObservers.push(this); }
        observe(target) { this.target = target; this.observing = true; }
        disconnect() { this.disconnected = true; this.observing = false; }
      },
      SteamClient: {
        Window: {
          HideWindow() { hiddenByWindow++; },
        },
      },
    },
    _menu: menu,
    _doc: doc,
    _observers: popupObservers,
    get hiddenByFiber() { return hiddenByFiber; },
    get hiddenByWindow() { return hiddenByWindow; },
  };
  return popup;
}

function makePopupManager(initialPopups) {
  const popups = (initialPopups || []).slice();
  const callbacks = [];
  return {
    GetPopups() { return popups.slice(); },
    AddPopupCreatedCallback(cb) { callbacks.push(cb); },
    addPopup(popup) {
      popups.push(popup);
      for (const cb of callbacks) cb(popup);
    },
  };
}

function makeAllRootMenus(gamesItems, opts) {
  const games = buildRootMenuPopup("Games Root Menu", gamesItems || [
    "View Games Library", "---",
    "Activate a Product on Steam...",
    "Redeem a Steam Wallet Code...",
    "Manage Gifts and Guest Passes...",
    "Add a Non-Steam Game to My Library...",
  ], opts);
  const steam = buildRootMenuPopup("Steam Root Menu", ["Settings", "---", "Exit"]);
  const view = buildRootMenuPopup("View Root Menu", ["Library", "Downloads"]);
  const friends = buildRootMenuPopup("Friends Root Menu", ["View Friends List"]);
  const help = buildRootMenuPopup("Help Root Menu", ["Steam Support", "---", "About Steam"]);
  return { games, others: [steam, view, friends, help], all: [steam, view, friends, games, help] };
}

function runMenu(labels, lang, gamesItems, opts) {
  const { root, head, body, menubar } = buildShell(labels);
  const menus = makeAllRootMenus(gamesItems, opts);
  const pm = makePopupManager(menus.all);
  const rpcCalls = [];
  const win = {
    opener: { g_PopupManager: pm },
    Millennium: {
      callServerMethod(plugin, fn, args) {
        rpcCalls.push({ plugin, fn, args });
        return Promise.resolve('{"success":true,"loaded":true}');
      },
    },
  };
  const ctx = {
    window: win,
    document: makeDocument(root, head, body, "Steam"),
    location: { hostname: "steamloopback.host" },
    navigator: { language: lang || "en" },
    console: { log() {} },
    setTimeout: () => 0,
    clearTimeout: () => {},
    MutationObserver: class { observe() {} disconnect() {} },
  };
  vm.createContext(ctx);
  vm.runInContext(SOURCE, ctx, { filename: "lumen_menu.js" });
  return {
    moonBtn: findById(root, "lumen-moon-btn"),
    menubar,
    gamesPopup: menus.games,
    otherPopups: menus.others,
    rpcCalls,
  };
}

let failures = 0;
function check(name, cond) {
  if (cond) console.log("ok   " + name);
  else { console.error("FAIL " + name); failures++; }
}

// ── 1. All locales: no moon button, Lumen at end of Games Root Menu ─────────
const LANGS = {
  "en":    { bar: ["Steam", "View", "Friends", "Games", "Help"],
             games: ["View Games Library", "---", "Add a Non-Steam Game to My Library..."] },
  "pt-BR": { bar: ["Steam", "Exibir", "Amigos", "Jogos", "Ajuda"],
             games: ["Exibir biblioteca", "---", "Adicionar um jogo não Steam à biblioteca..."] },
  "ru":    { bar: ["Steam", "Вид", "Друзья", "Игры", "Справка"],
             games: ["Просмотр библиотеки игр", "---", "Добавить стороннюю игру в мою библиотеку..."] },
  "de":    { bar: ["Steam", "Ansicht", "Freunde", "Spiele", "Hilfe"],
             games: ["Spielebibliothek anzeigen", "---", "Steam-fremdes Spiel meiner Bibliothek hinzufügen..."] },
  "fr":    { bar: ["Steam", "Afficher", "Amis", "Jeux", "Aide"],
             games: ["Afficher la bibliothèque de jeux", "---", "Ajouter un jeu non Steam à ma bibliothèque..."] },
  "ja":    { bar: ["Steam", "表示", "フレンド", "ゲーム", "ヘルプ"],
             games: ["ゲームライブラリを表示", "---", "非Steamゲームをマイライブラリに追加..."] },
  "zh-CN": { bar: ["Steam", "查看", "好友", "游戏", "帮助"],
             games: ["查看游戏库", "---", "添加非 Steam 游戏到我的库中..."] },
  "ar":    { bar: ["Steam", "عرض", "الأصدقاء", "الألعاب", "مساعدة"],
             games: ["عرض مكتبة الألعاب", "---", "إضافة لعبة غير Steam..."] },
};

for (const [lang, cfg] of Object.entries(LANGS)) {
  const res = runMenu(cfg.bar, lang, cfg.games);
  const menu = res.gamesPopup._menu;
  const kids = menu.children;
  const item = findById(menu, "lumen-games-menu-item");
  const sep = findById(menu, "lumen-games-menu-sep");
  const othersClean = res.otherPopups.every((p) => !findById(p._menu, "lumen-games-menu-item"));
  check(`[${lang}] no moon button in top menubar`, res.moonBtn === null);
  check(`[${lang}] Lumen anchored at bottom of Games menu with native class and separator`,
    item !== null
      && item.textContent === "Lumen"
      && !item.textContent.includes("🌕")
      && item.getAttribute("role") === "menuitem"
      && item.className.includes("contextMenuItem")
      && kids[kids.length - 1] === item
      && sep !== null
      && sep.tagName === "HR"
      && kids[kids.length - 2] === sep
      && othersClean);
}

// ── 2. Click + keyboard activation dismisses menu and opens Lumen overlay ───
{
  const res = runMenu(LANGS["pt-BR"].bar, "pt-BR", LANGS["pt-BR"].games);
  const item = findById(res.gamesPopup._menu, "lumen-games-menu-item");
  item.click();
  check("click dismisses Games menu via native menu callback", res.gamesPopup.hiddenByFiber === 1);
  check("click triggers __lumenOpen", res.rpcCalls.some((c) => c.fn === "__lumenOpen"));
}

{
  // Fallback dismissal via SteamClient.Window.HideWindow when fiber is absent
  const res = runMenu(LANGS.en.bar, "en", LANGS.en.games, { withFiber: false });
  const item = findById(res.gamesPopup._menu, "lumen-games-menu-item");
  item.dispatch("keydown", { key: "Enter" });
  check("Enter key falls back to SteamClient.Window.HideWindow", res.gamesPopup.hiddenByWindow === 1);
  check("Enter key triggers __lumenOpen", res.rpcCalls.some((c) => c.fn === "__lumenOpen"));
}

// ── 3. Late-appearing menubar + Games Root Menu (cold start) ────────────────
{
  const root = new El("div");
  const head = new El("div"); root.appendChild(head);
  const body = new El("div"); root.appendChild(body);
  const titlebar = new El("div"); body.appendChild(titlebar);
  const pm = makePopupManager([]);
  const queue = [];
  const win = { opener: { g_PopupManager: pm } };
  const ctx = {
    window: win,
    document: makeDocument(root, head, body, "Steam"),
    location: { hostname: "steamloopback.host" },
    navigator: { language: "pt-BR" },
    console: { log() {} },
    setTimeout: (fn) => { queue.push(fn); return queue.length; },
    clearTimeout: () => {},
    MutationObserver: class { observe() {} disconnect() {} },
  };
  vm.createContext(ctx);
  vm.runInContext(SOURCE, ctx, { filename: "lumen_menu.js" });

  let gamesPopup = null;
  for (let tick = 1; tick <= 80; tick++) {
    if (tick === 45) {
      const menubar = new El("div");
      LANGS["pt-BR"].bar.forEach((label, idx) => {
        const wrap = new El("div");
        if (idx === 0) {
          const inner = new El("div");
          inner.appendChild(new El("div"));
          inner.appendText(label);
          wrap.appendChild(inner);
        } else {
          const leaf = new El("div"); leaf.textContent = label; wrap.appendChild(leaf);
        }
        menubar.appendChild(wrap);
      });
      titlebar.appendChild(menubar);
      gamesPopup = buildRootMenuPopup("Games Root Menu", LANGS["pt-BR"].games);
      pm.addPopup(gamesPopup);
    }
    const fn = queue.shift();
    if (!fn) break;
    fn();
  }
  const item = gamesPopup && findById(gamesPopup._menu, "lumen-games-menu-item");
  check("[late] anchored in Games menu after late creation (tick 45)",
    item !== null && gamesPopup._menu.lastElementChild === item);
  check("[late] still no moon button in top menubar", findById(root, "lumen-moon-btn") === null);
}

// ── 4. Popup MutationObserver keeps Lumen at the bottom after re-renders ────
{
  const res = runMenu(LANGS["pt-BR"].bar, "pt-BR", LANGS["pt-BR"].games);
  const menu = res.gamesPopup._menu;
  const obs = res.gamesPopup._observers.find((o) => o.observing);
  check("[popup-observer] observing Games Root Menu popup", Boolean(obs));

  // Simulate Steam appending a new native menu item after Lumen
  const extra = new El("div");
  extra.setAttribute("role", "menuitem");
  extra.className = "_2jXHP0742MyApMUVUM8IFn contextMenuItem";
  extra.textContent = "Extra Steam Item";
  menu.appendChild(extra);
  obs.cb([], obs);
  const kidsAfterAppend = menu.children;
  const itemAfterAppend = findById(menu, "lumen-games-menu-item");
  check("[popup-observer] moves Lumen back to the bottom when Steam appends an item",
    kidsAfterAppend[kidsAfterAppend.length - 1] === itemAfterAppend
      && kidsAfterAppend[kidsAfterAppend.length - 2].id === "lumen-games-menu-sep"
      && menu.children.filter((c) => c.id === "lumen-games-menu-item").length === 1);

  // Simulate React wiping Lumen from the menu
  itemAfterAppend.remove();
  obs.cb([], obs);
  const restored = findById(menu, "lumen-games-menu-item");
  check("[popup-observer] re-adds Lumen at bottom if React removes it",
    restored !== null && menu.lastElementChild === restored);
}

// ── 5. Main document observer detects menubar immediately & disconnects ─────
{
  const root = new El("div");
  const head = new El("div"); root.appendChild(head);
  const body = new El("div"); root.appendChild(body);
  const titlebar = new El("div"); body.appendChild(titlebar);
  const menus = makeAllRootMenus(LANGS.en.games);
  const pm = makePopupManager(menus.all);

  const timers = [];
  const observers = [];
  const calls = [];
  const ctx = {
    window: {
      opener: { g_PopupManager: pm },
      Millennium: {
        callServerMethod(plugin, fn) {
          calls.push(fn);
          return Promise.resolve('{"success":true,"loaded":true}');
        },
      },
    },
    document: makeDocument(root, head, body, "Steam"),
    location: { hostname: "steamloopback.host" },
    navigator: { language: "en" },
    console: { log() {} },
    setTimeout: (fn) => { timers.push(fn); return timers.length; },
    clearTimeout: () => {},
    MutationObserver: class {
      constructor(cb) { this.cb = cb; this.disconnected = false; observers.push(this); }
      observe() { this.observing = true; }
      disconnect() { this.disconnected = true; this.observing = false; }
    },
  };
  vm.createContext(ctx);
  vm.runInContext(SOURCE, ctx, { filename: "lumen_menu.js" });

  const docObservers = observers.filter((o) => o.observing);
  const menubar = new El("div");
  LANGS.en.bar.forEach((label, idx) => {
    const wrap = new El("div");
    if (idx === 0) {
      const inner = new El("div");
      inner.appendChild(new El("div"));
      inner.appendText(label);
      wrap.appendChild(inner);
    } else {
      const leaf = new El("div"); leaf.textContent = label; wrap.appendChild(leaf);
    }
    menubar.appendChild(wrap);
  });
  titlebar.appendChild(menubar);

  let readyBy = null;
  for (const o of docObservers) {
    o.cb([], o);
    if (calls.includes("GetSlsLoaded")) { readyBy = o; break; }
  }
  check("[doc-observer] menubar mutation triggers shell readiness (GetSlsLoaded) and stops scanning",
    readyBy !== null && readyBy.disconnected === true && findById(root, "lumen-moon-btn") === null);
}

// ── 6. Store/Community web view stays overlay-only ──────────────────────────
{
  const { root, head, body } = buildShell(LANGS.en.bar);
  const menus = makeAllRootMenus(LANGS.en.games);
  const pm = makePopupManager(menus.all);
  const ctx = {
    window: { opener: { g_PopupManager: pm } },
    document: makeDocument(root, head, body, "Store"),
    location: { hostname: "store.steampowered.com" },
    navigator: { language: "en" },
    console: { log() {} },
    setTimeout: () => 0,
    clearTimeout: () => {},
    MutationObserver: class { observe() {} disconnect() {} },
  };
  vm.createContext(ctx);
  vm.runInContext(SOURCE, ctx, { filename: "lumen_menu.js" });
  check("[webview] does not touch Games menu or menubar",
    findById(menus.games._menu, "lumen-games-menu-item") === null
      && findById(root, "lumen-moon-btn") === null);
}

if (failures) {
  console.error(`\n${failures} check(s) failed`);
  process.exit(1);
}
console.log("\nall ok");
