// Extend the stock Cloud and playtime displays, not Steam's app identity or sync state.
(function () {
  "use strict";
  // SharedJSContext replaces /index.html with its current client route before
  // Lumen's first-paint gate opens. This is still the same top-level document.
  const path = window.location.pathname;
  if (window !== window.top || window.location.origin !== "https://steamloopback.host" ||
      (path !== "/index.html" && !path.startsWith("/routes/")) || window.__lumenShortcutCloudStatus) return;
  window.__lumenShortcutCloudStatus = true;

  function unsignedShortcutId(id) {
    if (!Number.isInteger(id) || id < -0x80000000 || id > 0xffffffff ||
        (id >>> 0) < 0x80000000) return null;
    return id >>> 0;
  }

  function shortcutId(details, overview) {
    const id = unsignedShortcutId(details?.unAppID);
    return id !== null && overview?.BIsShortcut?.() === true ? id : null;
  }

  let sequence = 0;
  const pending = new Map();
  window.__lumenResolveShortcutCloud = function (id, raw) {
    pending.get(id)?.(raw);
  };

  function uint32(value) {
    return Number.isInteger(value) && value >= 0 && value <= 0xffffffff;
  }

  function statusKey(appid, login = window.loginStore?.accountName, token = window.__lumenKey) {
    return JSON.stringify([login, appid, token]);
  }

  function currentStatus(status, appid) {
    if (!status || status.key !== statusKey(appid)) return null;
    // The binding resolves the login even before Steam's friend store is online.
    const account = window.friendStore?.currentUserSteamID?.GetAccountID?.();
    return account == null || status.account === account ? status : null;
  }

  function requestStatus(login, appid) {
    const token = window.__lumenKey;
    if (!login || !token || typeof window.__lumenSend !== "function") return Promise.resolve(null);
    const key = statusKey(appid, login, token);
    return new Promise((resolve) => {
      const id = "shortcut-cloud-status-" + (++sequence);
      const timeout = setTimeout(() => finish(), 1500);
      function finish(raw) {
        clearTimeout(timeout);
        pending.delete(id);
        try {
          const reply = JSON.parse(raw);
          if (typeof reply.ready !== "boolean" || reply.appid !== appid ||
              !uint32(reply.account) || !reply.account) return resolve(null);
          // Activity is independent of save configuration and readiness.
          resolve(currentStatus({ key, account: reply.account, ready: reply.ready,
            steam_disabled: reply.steam_disabled === true,
            minutes: uint32(reply.minutes) ? reply.minutes : 0,
            last_played: uint32(reply.last_played) ? reply.last_played : 0 }, appid));
        } catch (_) { resolve(null); }
      }
      pending.set(id, finish);
      try {
        window.__lumenSend(JSON.stringify({ id, fn: "LumenCloudShortcutStatus", k: token,
          args: { json: JSON.stringify({ login, appid }) } }));
      } catch (_) { finish(); }
    });
  }

  // Desktop mirrors its memory router into history.replaceState; its MobX
  // location can still point at the previous page when that event fires.
  // Gamepad can use browser routes instead.
  // Pair one check with this visit, not a cache of previously authorized apps.
  let pageApp = null, pageRead = null;
  function onPageEntry() {
    try {
      const memory = Array.isArray(window.tempNavStore?.m_history?.entries) && window.history?.state?.memoryhistory;
      const route = memory ? memory.initialEntries?.[memory.initialIndex] : window.location.pathname;
      const match = /^\/(?:routes\/)?library\/app\/(-?\d+)(?:[/?#]|$)/.exec(route);
      const id = match ? Number(match[1]) : null;
      if (id === pageApp) return; // ignore focus and history-state updates
      pageApp = id;
      pageRead = null;
      const appid = unsignedShortcutId(id), login = window.loginStore?.accountName;
      if (!appid || !login || !window.__lumenKey || appOverview({ unAppID: id })?.BIsShortcut?.() !== true) return;
      const read = { key: statusKey(appid), until: Date.now() + 500, request: requestStatus(login, appid) };
      pageRead = read;
      read.request.then((reply) => {
        if (pageRead !== read) return;
        if (!reply) pageRead = null;
        // A remembered opt-out still needs the native check before showing Cloud.
        else read.status = reply.steam_disabled ? { ...reply, ready: false } : reply;
      });
    } catch (_) { pageRead = null; }
  }

  function watchLibrary() {
    window.navigation?.addEventListener?.("currententrychange", onPageEntry);
  }

  // The client drops per-shortcut Cloud preferences at process exit. Keep an
  // explicit opt-out across launches, independently of the Lumen path switch.
  let lastChange = null;
  function rememberPreference(details) {
    const appid = unsignedShortcutId(details?.unAppID), login = window.loginStore?.accountName;
    if (!appid || !login || !window.__lumenKey || typeof details.bCloudEnabledForApp !== "boolean") return;
    lastChange = { appid, until: Date.now() + 1800 };
    try {
      window.__lumenSend(JSON.stringify({ id: "shortcut-pref-" + (++sequence), fn: "LumenCloudShortcutPreference",
        k: window.__lumenKey, args: { json: JSON.stringify({ login, appid, enabled: !details.bCloudEnabledForApp }) } }));
    } catch (_) {}
  }
  function canRestoreOptOut(id) {
    return lastChange?.appid !== unsignedShortcutId(id) || Date.now() >= lastChange.until;
  }

  // RequestAppDetails returns the cached object and RegisterForAppData reuses
  // the open page's subscription. Ask Steam for one fresh snapshot instead.
  function refreshDetails(status, id, restoreOptOut, onUnavailable) {
    const apps = window.SteamClient?.Apps, store = window.appDetailsStore;
    if (typeof apps?.RegisterForAppDetails !== "function" || typeof store?.AppDetailsChanged !== "function") return;
    let subscription, timeout, closed = false;
    function close() {
      closed = true;
      clearTimeout(timeout);
      const handle = subscription;
      subscription = null;
      try { handle?.unregister(); } catch (_) {}
    }
    try {
      const current = store.GetAppDetails(id);
      if (current?.unAppID !== id) return;
      if (!restoreOptOut && current.bCloudAvailable === true && current.bCloudEnabledForApp &&
          current.bCloudEnabledForAccount && current.bHasAnyLocalContent) return;
      timeout = setTimeout(close, 1500);
      subscription = apps.RegisterForAppDetails(id, (next) => {
        if (closed || next?.unAppID !== id) return;
        close();
        // Never replay an older snapshot over a newer update from the page.
        if (!currentStatus(status, unsignedShortcutId(id)) || window.appDetailsStore !== store ||
            store.GetAppDetails(id) !== current) return;
        // Don't turn an unsuccessful recovery into a new unavailable snapshot
        // that the next readiness poll would try to refresh again.
        if (current.bCloudAvailable !== true && next.bCloudAvailable !== true) {
          onUnavailable?.();
          return;
        }
        store.AppDetailsChanged(next);
        // Only restore an explicit OFF after a fresh native read. Never switch
        // on automatically, or let two mounted views invert the same change.
        if (restoreOptOut && next.bCloudAvailable && next.bCloudEnabledForAccount &&
            next.bCloudEnabledForApp === true && canRestoreOptOut(id)) {
          lastChange = { appid: unsignedShortcutId(id), until: Date.now() + 1800 };
          apps.ToggleAppSteamCloudEnabled(id);
        }
      });
      if (closed) close(); // Steam may deliver the snapshot before returning the handle.
      return close;
    } catch (_) { close(); }
  }

  function useReady(React, details, overview, playbar) {
    return useStatus(React, details, overview, playbar)?.ready === true;
  }

  function useStatus(React, details, overview, playbar = false, bars) {
    const appid = shortcutId(details, overview), key = statusKey(appid);
    const early = playbar && pageRead?.key === key && Date.now() < pageRead.until ? pageRead : null;
    const [verified, setVerified] = React.useState(bars?.get(key)?.status ?? null);
    React.useEffect(() => {
      if (!appid) { setVerified(null); return; }
      const opening = early === pageRead ? early : null;
      if (opening) pageRead = null;
      // The activity strip and Cloud row can mount in either order, or in
      // different Gamepad tabs. Keep one poll only while a view is mounted.
      const active = !opening && bars?.get(key);
      if (active) return active.subscribe(setVerified);
      const nativeId = details.unAppID;
      let cancelled = false, timer, cancelDetails, lastKey = null, lastUnavailable = null;
      let unavailableAttempts = 0;
      const listeners = new Set();
      const session = {
        status: opening?.status ?? null,
        subscribe(update) {
          listeners.add(update);
          update(session.status);
          return () => {
            listeners.delete(update);
            if (listeners.size) return;
            if (bars?.get(key) === session) bars.delete(key);
            cancelled = true; clearTimeout(timer); cancelDetails?.();
          };
        },
      };
      bars?.set(key, session);
      function retrySoon() {
        clearTimeout(timer);
        timer = setTimeout(refresh, 250);
      }
      async function refresh(first = false) {
        const accountName = window.loginStore?.accountName;
        const reply = accountName && await (first && opening && opening.key === statusKey(appid) ?
          opening.request : requestStatus(accountName, appid));
        if (cancelled) return;
        const status = currentStatus(reply, appid), previous = session.status;
        if (previous?.key !== status?.key || previous?.account !== status?.account || previous?.ready !== status?.ready ||
            previous?.minutes !== status?.minutes || previous?.last_played !== status?.last_played) {
          session.status = status;
          for (const update of listeners) update(status);
        }
        const nextKey = status?.ready ? status.key : null;
        const current = nextKey ? window.appDetailsStore?.GetAppDetails?.(nativeId) : null;
        const unavailable = current?.unAppID === nativeId && current.bCloudAvailable !== true ? current : null;
        // One fresh read can also return unavailable during a transition.
        // Retry within a bounded burst without feeding that reply back to the store.
        if (unavailable !== lastUnavailable || nextKey !== lastKey) unavailableAttempts = 0;
        lastUnavailable = unavailable;
        const refreshUnavailable = unavailable && unavailableAttempts < 3;
        const restore = nextKey && status.steam_disabled && canRestoreOptOut(nativeId) &&
          current?.bCloudEnabledForApp === true;
        // One short recovery on entry, not a faster background poll. Never
        // interrupt a native snapshot still in flight to start the retry.
        timer = setTimeout(refresh, 2000);
        if (first && playbar && !nextKey) retrySoon();
        if (nextKey !== lastKey || restore || refreshUnavailable) {
          if (unavailable) unavailableAttempts++;
          lastKey = nextKey;
          cancelDetails?.();
          cancelDetails = nextKey ? refreshDetails(status, nativeId, restore, first && playbar ? retrySoon : null) : undefined;
        }
      }
      refresh(true);
      return session.subscribe(setVerified);
    }, [appid, key]);
    return currentStatus(early ? early.status : verified, appid);
  }

  function replaceExact(source, edits) {
    for (const [before, after] of edits) {
      const index = source.indexOf(before);
      if (index < 0 || source.indexOf(before, index + before.length) !== -1) return null;
      source = source.slice(0, index) + after + source.slice(index + before.length);
    }
    return source;
  }

  // SteamRT64 1794536281, sp.js play-bar factory. Relax only the stock
  // shortcut exclusion, and only when both Lumen and Steam say it is eligible.
  // The account, per-app, and local-content gates still apply as in stock.
  const gamepadGate = "if(!ot.details.bCloudEnabledForApp||!ot.details.bCloudEnabledForAccount||!ot.details.bHasAnyLocalContent)return null;let $=u.tw.GetAppOverviewByAppID(ot.details.unAppID);if(!$||$.BIsModOrShortcut())return null;";
  const gamepadReplacement = "let $=u.tw.GetAppOverviewByAppID(ot.details.unAppID);const lumenReady=lumenUseReady(j,ot.details,$,true)&&ot.details.bCloudAvailable===true;" +
    "if(!ot.details.bCloudEnabledForApp||!ot.details.bCloudEnabledForAccount||!ot.details.bHasAnyLocalContent||!$||$.BIsModOrShortcut()&&!lumenReady)return null;";
  const desktopGate = "function Ot(ve){return!ve.details.bCloudEnabledForApp||!ve.details.bCloudEnabledForAccount||!ve.details.bHasAnyLocalContent?null:";
  const desktopReplacement = "function Ot(ve){const lumenOverview=u.tw.GetAppOverviewByAppID(ve.details.unAppID);" +
    "const lumenReady=lumenUseReady(j,ve.details,lumenOverview,true)&&ve.details.bCloudAvailable===true;" +
    "return!ve.details.bCloudEnabledForApp||!ve.details.bCloudEnabledForAccount||!ve.details.bHasAnyLocalContent||lumenOverview?.BIsShortcut?.()===true&&!lumenReady?null:";
  const playbarEdits = [
    [gamepadGate, gamepadReplacement],
    [desktopGate, desktopReplacement],
    ["className:le().PlayBarCloudStatusContainer,children:[(0,e.jsx)(fe,{...ve})",
      "className:le().PlayBarCloudStatusContainer,children:[(0,e.jsx)(fe,{...ve,lumenReady})"],
    ["if(!jt||jt.BIsModOrShortcut())return null;const $=ve.details.eCloudStatus",
      "if(!jt||jt.BIsModOrShortcut()&&!ve.lumenReady)return null;const $=ve.details.eCloudStatus"],
  ];

  // The shortcut Properties route is separate from General. Mount General's
  // native Cloud section there only when both the bridge and Steam advertise
  // availability. Keep Steam's checked value and actual toggle operation.
  const propertiesSlot = 'SteamClient.Apps.SetShortcutStartDir(Yr,qi)})};return(0,e.jsxs)(s.nB,{children:[(0,e.jsxs)("div",{className:Z().ShortcutRow';
  const toggleCall = 'SteamClient.Apps.ToggleAppSteamCloudEnabled(Yr.unAppID)';
  const preferenceEdit = [toggleCall, '(Mi.lumenShortcut&&lumenRemember(Yr),' + toggleCall + ')'];
  const propertiesEdits = [preferenceEdit, [propertiesSlot, propertiesSlot.replace('};return',
    '};const lumenReady=lumenUseReady(a,sr,Zt);return').replace('children:[',
    'children:[lumenReady&&sr.bCloudAvailable===true&&(0,e.jsx)(yt,{details:sr,lumenShortcut:true}),')]];

  function compile(source) {
    // Webpack still initializes the matching module's own bindings and
    // imports. If CSP blocks compilation, leave the stock factory alone.
    return new Function("lumenUseReady", "lumenRemember", "return (" + source + ");")(useReady, rememberPreference);
  }

  const spChunk = 3714, playbarId = 89980, propertiesId = 24053;
  function stage(factories) {
    try {
      if (typeof factories?.[playbarId] !== "function" ||
          typeof factories[propertiesId] !== "function") return;
      const playbar = String(factories[playbarId]), properties = String(factories[propertiesId]);
      if (!playbar.includes("SteamClient.Cloud.RetryAppSync(") ||
          !playbar.includes("SteamClient.Cloud.ResolveAppSyncConflict(") || !playbar.includes("CloudStatusRow") ||
          !properties.includes("SteamClient.Apps.ToggleAppSteamCloudEnabled(") ||
          !properties.includes("#AppProperties_ShortcutPage") ||
          !properties.includes("function yt(Mi){const{details:Yr}=Mi")) return;
      const playbarSource = replaceExact(playbar, playbarEdits);
      const propertiesSource = replaceExact(properties, propertiesEdits);
      if (!playbarSource || !propertiesSource) return;
      const nativePlaybar = compile(playbarSource), nativeProperties = compile(propertiesSource);
      factories[playbarId] = nativePlaybar;
      factories[propertiesId] = nativeProperties;
      watchLibrary();
    } catch (_) {}
  }

  function fingerprint(source) {
    // A version check, not an authentication boundary. Re-audit the slices and
    // their free variables before accepting another build.
    let hash = 0x811c9dc5;
    for (let i = 0; i < source.length; ++i) hash = Math.imul(hash ^ source.charCodeAt(i), 0x01000193);
    return hash >>> 0;
  }

  function slice(source, start, end) {
    const from = source.indexOf(start), to = source.indexOf(end, from + start.length);
    if (from < 0 || to < 0) throw new Error("Missing Steam Cloud source boundary");
    return source.slice(from, to);
  }

  function installLive(loader) {
    if (loader?.O?.j?.(spChunk) !== true) return false;
    const sourceOf = Function.prototype.toString;
    const playbar = sourceOf.call(loader.m[playbarId]), properties = sourceOf.call(loader.m[propertiesId]);
    if (fingerprint(playbar) !== 0x9e69ffb9 || fingerprint(properties) !== 0xe8f0a9cd) return false;

    const jsx = loader(62540), descriptor = Object.getOwnPropertyDescriptor(jsx, "jsx");
    const make = descriptor?.value;
    if (!descriptor?.configurable || !descriptor.writable || typeof make !== "function" || make !== jsx.jsxs ||
        fingerprint(sourceOf.call(make)) !== 0x3f2e743a) return false;

    const stockGamepad = loader(playbarId).sD;
    if (stockGamepad?.$$typeof !== Symbol.for("react.memo")) return false;
    const stockDesktop = slice(playbar, "function Ot(ve)", "function fe(ve)");
    const patchedPlaybar = replaceExact(slice(playbar, "function Yt(ve,ot)", "function pe(ve)"), playbarEdits);
    if (!patchedPlaybar) return false;

    // Compile only the Cloud definitions, not either factory body. In
    // particular, don't create another Properties dialog store or run decorators
    // on any of Steam's existing components. These imports are the stock bindings.
    const { desktop, gamepad } = compile(`t=>{
      const e=t(62540),u=t(90544),m=t(46521),h=t(41230),j=t(63696),y=t(16724),
        E=t(38850),L=t(76142),p=t(69385),k=t(47438),H=t(8658),U=t(7727),te=t(78999),le=t.n(t(96821));
      ${patchedPlaybar}
      return {desktop:(0,h.PA)(Ot),gamepad:He};
    }`)(loader);
    const section = replaceExact(slice(properties, "function yt(Mi)", "function nr(Mi,Yr,Vr)"), [preferenceEdit]);
    if (!section) return false;
    const cloudSection = compile(`t=>{
      const e=t(62540),s=t(50777),c=t(8658),l=t(39828),d=t(7727),X=t(32951),tr=t(69766),Z=t.n(t(78023));
      ${section}
      ${slice(properties, "function hr(Mi)", "function tt()")}
      ${slice(properties, "function xn(Mi)", "function fn(Mi)")}
      return yt;
    }`)(loader);
    const React = loader(63696), { PA: observe } = loader(41230);
    const { nB: DialogBody } = loader(50777), { H: detailsStore } = loader(32558);
    const { tw: appStore } = loader(90544), { q: PagedSettings } = loader(51414);
    const shortcutRoute = loader(72500).BV.AppProperties.Shortcut;
    const propertiesClass = loader(78023).AppProperties;
    if (!propertiesClass || !DialogBody || typeof PagedSettings !== "function") return false;
    const route = shortcutRoute();
    const ShortcutCloudSection = observe(function ({ appId }) {
      const details = detailsStore.GetAppDetails(appId);
      const overview = appStore.GetAppOverviewByAppID(appId);
      const ready = useReady(React, details, overview);
      return ready && unsignedShortcutId(details.unAppID) === unsignedShortcutId(appId) &&
        details.bCloudAvailable === true ? make(DialogBody, { children: make(cloudSection, { details, lumenShortcut: true }) }) : null;
    });

    // Hook only JSX element creation, not reconciliation or existing fibers.
    // Desktop and Gamepad still get their original slot and React context;
    // Properties keeps its original page and adds a sibling inside the same tab.
    function shortcutCloudJsx(type, props, key) {
      try {
        if (type === stockGamepad || typeof type === "function" && type.name === "Ot" &&
            sourceOf.call(type) === stockDesktop) {
          // Keep polling across availability changes; the components gate visibility.
          if (shortcutId(props?.details, props?.overview) !== null) {
            return make(type === stockGamepad ? gamepad : desktop, props, key);
          }
        } else if (type === PagedSettings && props?.className?.split(" ").includes(propertiesClass)) {
          const pages = props.pages;
          const index = pages.findIndex((page) => page?.route === route);
          const page = pages[index], content = page?.content, appId = content?.props?.appId;
          const id = unsignedShortcutId(appId);
          if (id !== null && (page.link === shortcutRoute(id) || page.link === shortcutRoute(id | 0)) &&
              content.type?.$$typeof === Symbol.for("react.memo")) {
            const updated = pages.slice();
            updated[index] = { ...page, content: make(jsx.Fragment, { children: [
              content, make(ShortcutCloudSection, { appId }, "lumen-cloud:" + appId),
            ] }) };
            return make(type, { ...props, pages: updated }, key);
          }
        }
      } catch (_) { /* Let the original call handle an unexpected element shape. */ }
      return make.apply(this, arguments);
    }
    // Gamepad renderers temporarily replace SP_JSX.jsx and can restore a
    // snapshot taken *before* Lumen attached. Recognize only that exact stock
    // function, leaving probes and other plugins' replacements untouched.
    let current = shortcutCloudJsx;
    Object.defineProperty(jsx, "jsx", {
      configurable: true, enumerable: descriptor.enumerable,
      get() { return current; },
      set(next) { current = next === make ? shortcutCloudJsx : next; },
    });
    watchLibrary();
    return true;
  }

  // ---------------------------------------------------------------------------
  // Vite/ES-module client (steamui `library.js?contenthash=U-QAYmgs`, Dec 16
  // 2026). There is no webpack loader any more: the Cloud components live as
  // private bindings of one ~9.5 MB module, so they cannot be re-compiled or
  // replaced. Instead we wrap React's JSX builder (a mutable CommonJS exports
  // object that the module reads at call time) and wrap the three stock
  // renderers *by calling them ourselves*:
  //   - Desktop `LJn` (play-bar container) and `RJn` (row), identified by source.
  //   - Gamepad `IJn` (play-bar row): mobx observer, identified as the second
  //     child of the exact details-tab container created by its parent.
  //   - Shortcut Properties page (`Oxa`, mobx observer): identified as the
  //     `/shortcut` entry of the PagedSettings `pages` list.
  // While a stock renderer runs synchronously inside our wrapper, the shortcut's
  // overview reports `BIsModOrShortcut() === false`, so Steam's own markup,
  // status, progress and conflict/retry dialogs render untouched. The wrapper
  // still requires Lumen readiness and Steam's `bCloudAvailable`, exactly like
  // the webpack build.
  // ---------------------------------------------------------------------------
  const esmBuild = Object.freeze({
    library: "/library.js?contenthash=U-QAYmgs",
    jsx: "/chunk~9302435e81.js?contenthash=DpC9ZrAj",
    shared: "/chunk~3126832f23.js?contenthash=CGzBZlWe",
    makeHash: 0xf7637d19, barName: "LJn", barHash: 0x42b9d33b, rowName: "RJn", rowHash: 0x3abfdae0,
    gamepadClass: "FxbXgQP6ze4-", activityClass: "DX26wbzR1iU-",
  });
  const memoType = Symbol.for("react.memo"), forwardRefType = Symbol.for("react.forward_ref");

  function samePinnedUrl(url, pinned) {
    try {
      const parsed = new URL(url, window.location.href);
      return parsed.origin === window.location.origin && parsed.pathname + parsed.search === pinned;
    } catch (_) { return false; }
  }

  function appOverview(details) {
    try { return window.appStore?.GetAppOverviewByAppID?.(details?.unAppID) ?? null; } catch (_) { return null; }
  }

  function localize(token, ...args) {
    const text = window.LocalizationManager?.LocalizeString?.(token);
    if (typeof text !== "string" || text === token) return null;
    return args.reduce((out, arg, index) => out.replace(`%${index + 1}$s`, String(arg ?? "")), text);
  }

  // Calls a stock renderer (plain function, or the render function inside a
  // memo/forwardRef) from the wrapper's own render, so its hooks belong to the
  // wrapper's fiber. Hook counts stay stable because the stock function is
  // always called for a shortcut, whether or not the result is shown.
  function stockRender(type) {
    if (typeof type === "function") return type;
    if (type?.$$typeof !== memoType) return null;
    const inner = type.type;
    if (typeof inner === "function") return inner;
    return inner?.$$typeof === forwardRefType && typeof inner.render === "function" ? inner.render : null;
  }

  function renderStock(stock, props, overview) {
    const render = stockRender(stock);
    if (!render || !overview || overview.BIsShortcut?.() !== true) return null;
    const own = Object.getOwnPropertyDescriptor(overview, "BIsModOrShortcut");
    try {
      Object.defineProperty(overview, "BIsModOrShortcut", { configurable: true, writable: true, value: () => false });
    } catch (_) { return null; }
    try { return render(props, null); } finally {
      try {
        if (own) Object.defineProperty(overview, "BIsModOrShortcut", own);
        else delete overview.BIsModOrShortcut;
      } catch (_) { /* The stock prototype method is still the original one. */ }
    }
  }

  function isToggleElement(element) {
    const props = element?.props;
    return element?.type != null && typeof props?.onChange === "function" &&
      typeof props.checked === "boolean" && typeof props.label === "string";
  }

  function makeEsmComponents(React, make) {
    const bars = new Map();
    function useBarStatus(details, overview = appOverview(details)) {
      return useStatus(React, details, overview, true, bars);
    }

    function ActivityBar(props) {
      const children = props.children, details = children[4].props.details;
      const status = useBarStatus(details);
      const minutes = details.nPlaytimeForever ?? 0, last = details.rtLastTimePlayed ?? 0;
      if (!status || (status.minutes <= minutes && status.last_played <= last)) return make("div", props);

      // lW (last played) also checks total minutes. Only these two stock
      // children see the projection; LJn and Steam keep the native snapshot.
      const projected = { ...details };
      if (status.minutes > minutes) projected.nPlaytimeForever = status.minutes;
      if (status.last_played > last) projected.rtLastTimePlayed = status.last_played;
      const updated = children.slice();
      for (const i of [4, 5]) {
        const child = children[i];
        updated[i] = make(child.type, { ...child.props, details: projected }, child.key ?? undefined);
      }
      return make("div", { ...props, children: updated });
    }

    function DesktopRow({ lumenStock, ...props }) {
      return renderStock(lumenStock, props, appOverview(props.details));
    }

    // LJn returns null before creating RJn if the first snapshot has Cloud
    // disabled. Keep the readiness/recovery effect above that native gate.
    function DesktopBar({ lumenStock, ...props }) {
      const ready = useBarStatus(props.details)?.ready;
      const bar = lumenStock(props);
      const children = bar?.props?.children, row = children?.[0];
      if (!ready || props.details.bCloudAvailable !== true || !Array.isArray(children) ||
          typeof row?.type !== "function" || row.type.name !== esmBuild.rowName ||
          fingerprint(Function.prototype.toString.call(row.type)) !== esmBuild.rowHash) return bar;
      const updated = children.slice();
      updated[0] = make(DesktopRow, { ...row.props, lumenStock: row.type }, row.key);
      return make(bar.type, { ...bar.props, children: updated }, bar.key);
    }

    function StatusRow(all) {
      const { lumenStock, ...props } = all;
      const overview = appOverview(props.details);
      const ready = useBarStatus(props.details, overview)?.ready && props.details?.bCloudAvailable === true;
      const row = renderStock(lumenStock, props, overview);
      return ready ? row : null;
    }

    function cloudSignature(details) {
      return [details?.bCloudAvailable, details?.bCloudEnabledForApp, details?.bCloudEnabledForAccount].join();
    }

    // Stock General owns the real Cloud section, but shortcut Properties never
    // mounts it. Reuse the stock toggle component from the page's own output.
    function ShortcutPage(all) {
      const { lumenStock, ...props } = all;
      const details = window.appDetailsStore?.GetAppDetails?.(props.appId);
      const overview = appOverview(details);
      const ready = useReady(React, details, overview) && details?.bCloudAvailable === true;
      const [, setRevision] = React.useState(0);
      React.useEffect(() => {
        let cancelled = false, timer, last = cloudSignature(window.appDetailsStore?.GetAppDetails?.(props.appId));
        function poll() {
          if (cancelled) return;
          const next = cloudSignature(window.appDetailsStore?.GetAppDetails?.(props.appId));
          if (next !== last) { last = next; setRevision((revision) => revision + 1); }
          timer = setTimeout(poll, 500);
        }
        timer = setTimeout(poll, 500);
        return () => { cancelled = true; clearTimeout(timer); };
      }, [props.appId]);
      const page = renderStock(lumenStock, props, overview);
      const children = page?.props?.children;
      if (!ready || !Array.isArray(children)) return page;
      const model = children.filter(isToggleElement).pop();
      const label = localize("#AppProperties_EnableSteamCloud", details.strDisplayName);
      if (!model || !label) return page;
      const toggle = make(model.type, {
        ...model.props, label, disabled: !details.bCloudEnabledForAccount,
        checked: details.bCloudEnabledForApp === true && details.bCloudEnabledForAccount === true,
        onChange: () => {
          const current = window.appDetailsStore?.GetAppDetails?.(props.appId) ?? details;
          rememberPreference(current);
          window.SteamClient?.Apps?.ToggleAppSteamCloudEnabled?.(current.unAppID);
        },
      }, "lumen-shortcut-cloud");
      const at = children.indexOf(model);
      return make(page.type, { ...page.props, children: [
        ...children.slice(0, at), toggle, ...children.slice(at),
      ] }, page.key);
    }
    return { ActivityBar, DesktopBar, StatusRow, ShortcutPage };
  }

  function createEsmJsx(make, components) {
    const { ActivityBar, DesktopBar, StatusRow, ShortcutPage } = components;
    const sourceOf = Function.prototype.toString;
    return function shortcutCloudJsx(type, props, key) {
      try {
        if (typeof type === "function" && type.name === esmBuild.barName &&
            fingerprint(sourceOf.call(type)) === esmBuild.barHash) {
          if (shortcutId(props?.details, appOverview(props?.details)) !== null) {
            return make(DesktopBar, { ...props, lumenStock: type }, key);
          }
        } else if (type === "div" && props?.className === esmBuild.activityClass &&
            Array.isArray(props.children) && props.children.length === 9) {
          const [, , bar, , last, time] = props.children, details = last?.props?.details;
          if (details && time?.props?.details === details &&
              (bar === false || (bar?.type === DesktopBar && bar.props.details === details)) &&
              shortcutId(details, appOverview(details)) !== null) {
            return make(ActivityBar, props, key);
          }
        } else if (props?.className === esmBuild.gamepadClass && Array.isArray(props.children) &&
            props.children.length === 4) {
          // Gamepad details tab: <Header onNav={f}/> <CloudRow onFocus={f}/> ...
          const [header, row] = props.children;
          if (typeof row?.props?.onFocus === "function" && header?.props?.onNav === row.props.onFocus &&
              row.type?.$$typeof === memoType &&
              shortcutId(row.props.details, appOverview(row.props.details)) !== null) {
            const children = props.children.slice();
            children[1] = make(StatusRow, { ...row.props, lumenStock: row.type }, row.key);
            return make(type, { ...props, children }, key);
          }
        } else if (Array.isArray(props?.pages) && props.pages.length > 0) {
          const index = props.pages.findIndex((page) => typeof page?.route === "string" &&
            page.route.endsWith("/shortcut") && typeof page.link === "string" && page.link.endsWith("/shortcut"));
          const page = props.pages[index], content = page?.content, appId = content?.props?.appId;
          if (index >= 0 && unsignedShortcutId(appId) !== null && content.type?.$$typeof === memoType &&
              shortcutId(window.appDetailsStore?.GetAppDetails?.(appId) ?? { unAppID: appId }, appOverview({ unAppID: appId })) !== null) {
            const pages = props.pages.slice();
            pages[index] = { ...page, content: make(ShortcutPage, { ...content.props, lumenStock: content.type }, content.key) };
            return make(type, { ...props, pages }, key);
          }
        }
      } catch (_) { /* Let the original call handle an unexpected element shape. */ }
      return make.apply(this, arguments);
    };
  }

  let modulesState = "idle", moduleRetry;
  async function installModules() {
    const doc = window.document;
    if (modulesState !== "idle" || !doc || typeof window.fetch !== "function") return false;
    modulesState = "busy";
    let installed = false;
    try {
      const scripts = Array.from(doc.querySelectorAll("script[src]"), (node) => node.src);
      if (!scripts.some((src) => samePinnedUrl(src, esmBuild.library))) return false;
      const [jsxModule, sharedModule] = await Promise.all([
        import(window.location.origin + esmBuild.jsx), import(window.location.origin + esmBuild.shared)]);
      const exports = jsxModule?.t?.();
      const descriptors = ["jsx", "jsxs"].map((name) => Object.getOwnPropertyDescriptor(exports ?? {}, name));
      const make = descriptors[0]?.value;
      if (!descriptors.every((descriptor) => descriptor?.configurable && descriptor.writable) ||
          typeof make !== "function" || make !== exports.jsxs ||
          fingerprint(Function.prototype.toString.call(make)) !== esmBuild.makeHash) return false;
      // The shared chunk keeps `require_react` as a readable local; only its
      // minified export alias moves between builds.
      const sharedSource = await (await window.fetch(window.location.origin + esmBuild.shared)).text();
      const alias = /[{,]require_react as ([A-Za-z_$][\w$]*)/.exec(sharedSource)?.[1];
      const React = alias && typeof sharedModule[alias] === "function" ? sharedModule[alias]() : null;
      if (typeof React?.useState !== "function" || typeof React.useEffect !== "function") return false;
      const hooked = createEsmJsx(make, makeEsmComponents(React, make));
      for (const name of ["jsx", "jsxs"]) {
        let current = hooked;
        Object.defineProperty(exports, name, {
          configurable: true, enumerable: descriptors[0].enumerable,
          get() { return current; },
          // Gamepad notification renderers restore a snapshot taken before Lumen attached.
          set(next) { current = next === make ? hooked : next; },
        });
      }
      watchLibrary();
      installed = true;
    } catch (_) {
      installed = false;
    } finally {
      modulesState = installed ? "installed" : "idle";
    }
    return installed;
  }

  function stageChunk(entry) {
    if (!Array.isArray(entry?.[0]) || !entry[0].includes(spChunk)) return false;
    stage(entry[1]);
    return true;
  }

  // library.js drains its queue, replaces push, then requests sp.js as an
  // external script. For a new document, run after that push hand-off but
  // before the script can register and instantiate its startup dependencies.
  const chunks = window.webpackChunksteamui ??= [];
  if (!Array.isArray(chunks) || typeof chunks.push !== "function") return;
  if (chunks.push === Array.prototype.push && chunks.some(stageChunk)) return;
  let liveLoader, liveInstalled = false;
  // Called by the injector only after the normal DOM gate and binding token.
  window.__lumenInstallLiveShortcutCloud = function () {
    if (liveInstalled || !window.__lumenKey) return;
    try { liveInstalled = installLive(liveLoader); } catch (_) {}
    if (!liveInstalled) installModulesWithRetry(0);
  };
  // ES-module clients: the document is already past first paint when the
  // injector calls us, but give late chunks a few polls before giving up.
  function installModulesWithRetry(attempt) {
    installModules().then((installed) => {
      if (!installed && attempt < 3 && modulesState === "idle") {
        clearTimeout(moduleRetry);
        moduleRetry = setTimeout(() => installModulesWithRetry(attempt + 1), 2000);
      }
    });
  }
  function watch(loader) {
    if (loader?.m?.[playbarId] || loader?.m?.[propertiesId]) return;
    const push = chunks.push;
    if (push === Array.prototype.push) return;
    chunks.push = function onChunk(...entries) {
      if (entries.some(stageChunk) && chunks.push === onChunk) chunks.push = push;
      return push.apply(this, entries);
    };
  }
  chunks.push([[Symbol("lumen-shortcut-cloud")], {}, (loader) => {
    liveLoader = loader;
    if (chunks.push === Array.prototype.push) queueMicrotask(() => watch(loader));
    else watch(loader);
  }]);
})();
