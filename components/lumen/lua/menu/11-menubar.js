// LM-FRAGMENT Games dropdown entry + shell readiness + bootstrap + IIFE close
// LM-FRAGMENT source fragment of lumen_menu, assembled in order into ONE IIFE
// LM-FRAGMENT by boot.lua (read_menu_js). Not a standalone module. See 01-core.js.


  // ── shell menubar detection (for boot readiness / slsteam-moon check) ───────
  // Find the native menubar WITHOUT reading localized labels (Steam ships in
  // ~30 UI languages). We do NOT inject any icon or button into the top
  // menubar; we only use its presence to know the desktop shell has finished
  // painting so maybeWarnSlsNotLoaded() can run once at boot.
  function findMenubar() {
    function isItem(node) {
      var t = (node.textContent || "").trim();
      return t.length > 0 && t.length <= 24 && t.indexOf("\n") === -1;
    }

    var nodes = document.querySelectorAll("div,span,button,a");
    for (var i = 0; i < nodes.length; i++) {
      var bar = nodes[i];
      var kids = bar.children;
      if (!kids || kids.length < 4 || kids.length > 12) continue;
      var items = 0, hasSteam = false;
      for (var j = 0; j < kids.length; j++) {
        if (!isItem(kids[j])) continue;
        items++;
        if ((kids[j].textContent || "").trim() === "Steam") hasSteam = true;
      }
      if (hasSteam && items >= 4) {
        return { bar: bar, helpItem: bar.lastElementChild };
      }
    }
    return null;
  }

  // ── "Games" dropdown menu entry ("Games Root Menu" popup) ──────────────────
  // Steam renders each top-bar dropdown (Steam, View, Friends, Games, Help) as
  // a dedicated popup owned by SharedJSContext's g_PopupManager. Regardless of
  // Steam's UI language (e.g. "Jogos" in pt-BR, "Spiele" in de), the Games
  // dropdown popup always carries the internal title "Games Root Menu".
  // Appending a native-classed [role="menuitem"] at the bottom of its list
  // triggers Steam's own ContextMenuPosition MutationObserver so the popup
  // automatically resizes to fit the extra entry.
  function getPopupManager() {
    try {
      if (window.opener && window.opener.g_PopupManager) {
        return window.opener.g_PopupManager;
      }
    } catch (_) {}
    try {
      if (window.g_PopupManager) return window.g_PopupManager;
    } catch (_) {}
    return null;
  }

  function isGamesRootMenuPopup(popup) {
    if (!popup) return false;
    if (popup.m_strTitle === GAMES_MENU_TITLE) return true;
    try {
      var doc = popup.window && popup.window.document;
      if (doc && doc.title === GAMES_MENU_TITLE) return true;
    } catch (_) {}
    return false;
  }

  function findGamesMenuPopup() {
    var pm = getPopupManager();
    if (!pm || typeof pm.GetPopups !== "function") return null;
    var popups;
    try { popups = Array.from(pm.GetPopups()); } catch (_) { return null; }
    for (var i = 0; i < popups.length; i++) {
      if (isGamesRootMenuPopup(popups[i])) return popups[i];
    }
    return null;
  }

  // Dismiss Steam's Games dropdown cleanly before opening Lumen settings.
  function dismissGamesMenu(popup, popupDoc) {
    try {
      var target = popup && popup.m_element;
      if (!target && popupDoc && typeof popupDoc.getElementById === "function") {
        target = popupDoc.getElementById("popup_target");
      }
      var root = target && target.firstElementChild;
      if (root) {
        var keys = Object.keys(root);
        for (var i = 0; i < keys.length; i++) {
          if (keys[i].indexOf("__reactFiber") !== 0) continue;
          var fiber = root[keys[i]];
          for (var d = 0; d < 6 && fiber; d++, fiber = fiber.return) {
            var props = fiber.memoizedProps;
            if (!props) continue;
            if (typeof props.fnOnMenuItemSelected === "function") {
              props.fnOnMenuItemSelected();
              return;
            }
            if (props.instance && typeof props.instance.Hide === "function") {
              props.instance.Hide();
              return;
            }
          }
          break;
        }
      }
    } catch (_) {}
    try {
      var win = popup && popup.window;
      if (win && win.SteamClient && win.SteamClient.Window
          && typeof win.SteamClient.Window.HideWindow === "function") {
        win.SteamClient.Window.HideWindow();
      }
    } catch (_) {}
  }

  function findGamesMenuContainer(popupDoc) {
    if (!popupDoc || typeof popupDoc.querySelectorAll !== "function") return null;
    var nodes = popupDoc.querySelectorAll('[role="menuitem"], .contextMenuItem');
    var lastNative = null;
    for (var i = 0; i < nodes.length; i++) {
      var n = nodes[i];
      if (!n || n.id === GAMES_MENU_ITEM_ID) continue;
      lastNative = n;
    }
    if (!lastNative || !lastNative.parentElement) return null;
    var menu = lastNative.parentElement;
    var hr = null;
    var kids = menu.children || [];
    for (var j = 0; j < kids.length; j++) {
      if (kids[j].tagName === "HR" && kids[j].id !== GAMES_MENU_SEP_ID) {
        hr = kids[j];
        break;
      }
    }
    return {
      menu: menu,
      itemClass: lastNative.className || "contextMenuItem",
      hrClass: hr ? hr.className : "",
    };
  }

  function ensureGamesMenuItem(popup) {
    var popupDoc = null;
    try { popupDoc = popup && popup.window && popup.window.document; } catch (_) {}
    if (!popupDoc) return false;
    var found = findGamesMenuContainer(popupDoc);
    if (!found) return false;

    var menu = found.menu;
    var existing = typeof popupDoc.getElementById === "function"
      ? popupDoc.getElementById(GAMES_MENU_ITEM_ID) : null;
    var sep = typeof popupDoc.getElementById === "function"
      ? popupDoc.getElementById(GAMES_MENU_SEP_ID) : null;

    var kids = menu.children || [];
    var atEnd = existing && existing.parentElement === menu
      && kids.length > 0 && kids[kids.length - 1] === existing;
    var sepOk = !found.hrClass
      || (sep && sep.parentElement === menu
          && kids.length > 1 && kids[kids.length - 2] === sep);
    if (atEnd && sepOk) {
      if (existing.className !== found.itemClass) existing.className = found.itemClass;
      if (sep && sep.className !== found.hrClass) sep.className = found.hrClass;
      return true;
    }

    if (found.hrClass) {
      if (!sep) {
        sep = popupDoc.createElement("hr");
        sep.id = GAMES_MENU_SEP_ID;
      }
      if (sep.className !== found.hrClass) sep.className = found.hrClass;
    }

    if (!existing) {
      existing = popupDoc.createElement("div");
      existing.id = GAMES_MENU_ITEM_ID;
      existing.setAttribute("role", "menuitem");
      existing.setAttribute("unselectable", "on");
      existing.textContent = "Lumen";
      var activate = function (e) {
        if (e) {
          if (typeof e.preventDefault === "function") e.preventDefault();
          if (typeof e.stopPropagation === "function") e.stopPropagation();
        }
        dismissGamesMenu(popup, popupDoc);
        requestOpen();
      };
      existing.addEventListener("click", activate);
      existing.addEventListener("keydown", function (e) {
        if (e.key !== "Enter" && e.key !== " ") return;
        activate(e);
      });
    }
    if (existing.className !== found.itemClass) existing.className = found.itemClass;

    if (sep) menu.appendChild(sep);
    menu.appendChild(existing);
    return true;
  }

  var gamesPopup = null;
  var gamesObserver = null;
  var popupCallbackHooked = false;
  var gamesMenuAnchored = false;

  function watchGamesMenuPopup(popup) {
    if (!popup) return false;
    var popupDoc = null;
    try { popupDoc = popup.window && popup.window.document; } catch (_) {}
    if (!popupDoc) return false;

    if (gamesPopup !== popup) {
      if (gamesObserver) {
        try { gamesObserver.disconnect(); } catch (_) {}
        gamesObserver = null;
      }
      gamesPopup = popup;
      var MO = (popup.window && popup.window.MutationObserver)
        || (typeof MutationObserver === "function" ? MutationObserver : null);
      if (MO) {
        var root = (typeof popupDoc.getElementById === "function"
            && popupDoc.getElementById("popup_target"))
          || popupDoc.body || popupDoc.documentElement;
        if (root) {
          gamesObserver = new MO(function () {
            if (ensureGamesMenuItem(popup)) gamesMenuAnchored = true;
          });
          try {
            gamesObserver.observe(root, { childList: true, subtree: true });
          } catch (_) { gamesObserver = null; }
        }
      }
    }

    if (ensureGamesMenuItem(popup)) {
      if (!gamesMenuAnchored) {
        gamesMenuAnchored = true;
        log("anchored Lumen entry in Games menu");
      }
      return true;
    }
    return false;
  }

  function hookPopupManager() {
    if (popupCallbackHooked) return true;
    var pm = getPopupManager();
    if (!pm) return false;
    popupCallbackHooked = true;
    if (typeof pm.AddPopupCreatedCallback === "function") {
      try {
        pm.AddPopupCreatedCallback(function (popup) {
          if (isGamesRootMenuPopup(popup)) watchGamesMenuPopup(popup);
        });
      } catch (_) {}
    }
    return true;
  }

  var shellReady = false;

  // One anchor attempt. Detects shell readiness (for maybeWarnSlsNotLoaded)
  // and anchors the Lumen entry inside Steam's Games dropdown menu.
  function attemptAnchor() {
    window.__lumenAnchorAttempts = (window.__lumenAnchorAttempts || 0) + 1;

    var legacyBtn = typeof document.getElementById === "function"
      ? document.getElementById(BTN_ID) : null;
    if (legacyBtn && typeof legacyBtn.remove === "function") legacyBtn.remove();

    if (!shellReady) {
      var f = findMenubar();
      window.__lumenLastFind = f ? "found" : "null";
      if (f) {
        shellReady = true;
        stopDocObserver();
        // Steam has finished loading (the menubar exists): check whether
        // slsteam-moon actually injected, and warn if it didn't.
        maybeWarnSlsNotLoaded();
      }
    }

    hookPopupManager();
    var gm = findGamesMenuPopup();
    if (gm) watchGamesMenuPopup(gm);

    return shellReady && gamesMenuAnchored;
  }

  // While the desktop shell has not finished painting, watch the document for
  // the menubar so maybeWarnSlsNotLoaded() fires promptly without waiting for
  // the retry timer. Disconnects immediately once shellReady is latched.
  var docObserver = null, lastDocScan = 0, docScanPending = false;
  var DOC_SCAN_THROTTLE_MS = 200;

  function stopDocObserver() {
    if (!docObserver) return;
    try { docObserver.disconnect(); } catch (e) {}
    docObserver = null;
  }

  function docScan() {
    docScanPending = false;
    lastDocScan = Date.now();
    attemptAnchor();
  }

  function startDocObserver() {
    if (docObserver || typeof MutationObserver !== "function") return;
    docObserver = new MutationObserver(function () {
      if (docScanPending) return;
      if (shellReady) { stopDocObserver(); return; }
      var since = Date.now() - lastDocScan;
      if (since >= DOC_SCAN_THROTTLE_MS) { docScan(); return; }
      docScanPending = true;
      setTimeout(docScan, DOC_SCAN_THROTTLE_MS - since);
    });
    try {
      docObserver.observe(document.documentElement, { childList: true, subtree: true });
    } catch (e) { docObserver = null; }
  }

  var attempts = 0;
  var MAX_ATTEMPTS = 150; // ~30s fast + ~4min slow
  function tryAnchor() {
    if (attemptAnchor()) return;
    attempts++;
    if (attempts <= MAX_ATTEMPTS) setTimeout(tryAnchor, attempts <= 30 ? 1000 : 2000);
    else {
      if (!shellReady) log("menubar not found after extended wait; giving up (graceful)");
      if (!gamesMenuAnchored) log("Games Root Menu not found after extended wait; waiting for popup callback");
      stopDocObserver();
    }
  }

  // Only run shell readiness + Games menu anchoring in the main client shell.
  // Store/Community web views only need the overlay globals exposed above.
  var __lumenHost = (typeof location !== "undefined" && location.hostname) || "";
  if (__lumenHost === "store.steampowered.com" || __lumenHost === "steamcommunity.com") {
    log("web view (" + __lumenHost + "): overlay-only, no Games menu entry");
  } else {
    startDocObserver();
    tryAnchor();
  }
  log("loaded");
})();
