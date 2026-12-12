// Extend the stock Cloud components' eligibility, not Steam's app identity or sync state.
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

  function requestReady(login, appid) {
    if (typeof window.__lumenSend !== "function" || !window.__lumenKey) return Promise.resolve(false);
    return new Promise((resolve) => {
      const id = "shortcut-cloud-status-" + (++sequence);
      const timeout = setTimeout(() => finish(), 1500);
      function finish(raw) {
        clearTimeout(timeout);
        pending.delete(id);
        try {
          const reply = JSON.parse(raw);
          // The binding resolves login to a numeric local account and validates
          // it against the sidecar's account before returning ready=true.
          resolve(reply.ready === true && reply.appid === appid &&
            Number.isInteger(reply.account) && reply.account > 0 && reply.account <= 0xffffffff && reply);
        } catch (_) { resolve(false); }
      }
      pending.set(id, finish);
      try {
        window.__lumenSend(JSON.stringify({ id, fn: "LumenCloudShortcutStatus", k: window.__lumenKey,
          args: { json: JSON.stringify({ login, appid }) } }));
      } catch (_) { finish(); }
    });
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
  function refreshDetails(login, id, restoreOptOut) {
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
        if (window.loginStore?.accountName !== login || window.appDetailsStore !== store ||
            store.GetAppDetails(id) !== current) return;
        // Don't turn an unsuccessful recovery into a new unavailable snapshot
        // that the next readiness poll would try to refresh again.
        if (current.bCloudAvailable !== true && next.bCloudAvailable !== true) return;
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

  function useReady(React, details, overview) {
    const appid = shortcutId(details, overview);
    const login = window.loginStore?.accountName;
    const key = appid && login ? JSON.stringify([login, appid]) : null;
    const [verified, setVerified] = React.useState(null);
    React.useEffect(() => {
      setVerified(null);
      if (!appid) return;
      const nativeId = details.unAppID;
      let cancelled = false, timer, cancelDetails, lastKey = null, lastUnavailable = null;
      let unavailableAttempts = 0;
      async function refresh() {
        const accountName = window.loginStore?.accountName;
        const ready = accountName && await requestReady(accountName, appid);
        if (cancelled) return;
        const nextKey = ready && accountName === window.loginStore?.accountName ?
          JSON.stringify([accountName, appid]) : null;
        const current = nextKey ? window.appDetailsStore?.GetAppDetails?.(nativeId) : null;
        const unavailable = current?.unAppID === nativeId && current.bCloudAvailable !== true ? current : null;
        // One fresh read can also return unavailable during a transition.
        // Retry within a bounded burst without feeding that reply back to the store.
        if (unavailable !== lastUnavailable || nextKey !== lastKey) unavailableAttempts = 0;
        lastUnavailable = unavailable;
        const refreshUnavailable = unavailable && unavailableAttempts < 3;
        const restore = nextKey && ready.steam_disabled === true && canRestoreOptOut(nativeId) &&
          current?.bCloudEnabledForApp === true;
        if (nextKey !== lastKey || restore || refreshUnavailable) {
          if (unavailable) unavailableAttempts++;
          if (nextKey !== lastKey) setVerified(nextKey);
          lastKey = nextKey;
          cancelDetails?.();
          cancelDetails = nextKey ? refreshDetails(accountName, nativeId, restore) : undefined;
        }
        timer = setTimeout(refresh, 2000);
      }
      refresh();
      return () => { cancelled = true; clearTimeout(timer); cancelDetails?.(); };
    }, [appid]);
    return key !== null && verified === key;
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
  const gamepadReplacement = "let $=u.tw.GetAppOverviewByAppID(ot.details.unAppID);const lumenReady=lumenUseReady(j,ot.details,$)&&ot.details.bCloudAvailable===true;" +
    "if(!ot.details.bCloudEnabledForApp||!ot.details.bCloudEnabledForAccount||!ot.details.bHasAnyLocalContent||!$||$.BIsModOrShortcut()&&!lumenReady)return null;";
  const desktopGate = "function Ot(ve){return!ve.details.bCloudEnabledForApp||!ve.details.bCloudEnabledForAccount||!ve.details.bHasAnyLocalContent?null:";
  const desktopReplacement = "function Ot(ve){const lumenOverview=u.tw.GetAppOverviewByAppID(ve.details.unAppID);" +
    "const lumenReady=lumenUseReady(j,ve.details,lumenOverview)&&ve.details.bCloudAvailable===true;" +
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
    return true;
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
  };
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
