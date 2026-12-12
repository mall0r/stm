(function () {
  "use strict";
  if (window.__lumenLibraryShortcuts) return;
  window.__lumenLibraryShortcuts = true;

  // Steam already gives shortcuts canonicalAppType=Game, but explicitly
  // excludes them from All Games and Installed in Gamepad UI. Merge those
  // two view collections without altering any app metadata or ownership.
  function install() {
    const store = window.collectionStore;
    if (!store || typeof store.GetCollection !== "function" ||
        typeof store.GetCollectionForAppType !== "function") return false;
    const getCollection = store.GetCollection;
    const cache = new WeakMap();

    store.GetCollection = function (id) {
      const original = getCollection.apply(this, arguments);
      if ((id !== "all-games" && id !== "local-install") || !original) return original;
      try {
        if (typeof original.SetApps !== "function" || !original.apps) return original;
        const games = this.GetCollectionForAppType(1); // EAppTypeGame
        if (!games || !Array.isArray(games.allApps)) return original;
        const source = games.allApps;
        const base = new Set(original.apps);
        const included = new Set(base);
        for (const app of source) {
          if (!app || typeof app.BIsShortcut !== "function" || !app.BIsShortcut()) continue;
          if (id === "local-install" && !app.local_per_client_data?.installed) continue;
          included.add(app.appid);
        }
        if (included.size === base.size) return original;

        // Keep Steam's library ordering and the collection class (including
        // its own hidden-game, parental and visibility checks).
        const ids = [];
        for (const app of source) {
          if (app && included.delete(app.appid)) ids.push(app.appid);
        }
        ids.push(...included);
        const previous = cache.get(original);
        if (previous && previous.ids.length === ids.length &&
            ids.every((appid, index) => appid === previous.ids[index])) return previous.collection;
        const collection = new original.constructor(original.id, original.displayName);
        collection.SetApps(ids);
        cache.set(original, { ids, collection });
        return collection;
      } catch (_) {
        // Client updates may change these private UI interfaces. In that case
        // leave the native library view alone.
        return original;
      }
    };
    return true;
  }

  let attempts = 0;
  function connect() {
    try {
      if (install()) return;
    } catch (_) { return; }
    if (++attempts < 60) setTimeout(connect, 500);
  }
  connect();
})();
