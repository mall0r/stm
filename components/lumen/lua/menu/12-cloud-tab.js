// LM-FRAGMENT Cloud Saves tab (renderCloud) — CloudRedirect setup in-menu
// LM-FRAGMENT source fragment of lumen_menu, assembled in order into ONE IIFE
// LM-FRAGMENT by boot.lua (read_menu_js). Not a standalone module. See 01-core.js.
//
// Cloud settings use a draft: provider, credentials and activity sync are
// committed together only by "Save and restart". The running hook therefore
// never disagrees with a half-applied settings screen.

  // Poll handle for an in-flight sign-in, so switching tabs / re-rendering
  // cancels it instead of leaking a timer.
  var _cloudAuthTimer = null;
  var _cloudImportTimer = null;
  var _cloudApplied = null;
  var _cloudDraft = null;
  function cloudStopAuthPoll() {
    if (_cloudAuthTimer) { clearTimeout(_cloudAuthTimer); _cloudAuthTimer = null; }
  }
  function cloudStopImportPoll() {
    if (_cloudImportTimer) { clearTimeout(_cloudImportTimer); _cloudImportTimer = null; }
  }

  function cloudToggleRow(labelText, descText, checked, onChange) {
    var row = document.createElement("div");
    row.className = "lumen-row";
    var wrap = document.createElement("div");
    wrap.className = "lumen-lblwrap";
    var lbl = document.createElement("div");
    lbl.className = "lbl";
    lbl.textContent = labelText;
    wrap.appendChild(lbl);
    if (descText) {
      var d = document.createElement("div");
      d.className = "lumen-desc";
      d.textContent = descText;
      wrap.appendChild(d);
    }
    row.appendChild(wrap);
    var ctrl = document.createElement("span");
    ctrl.className = "lumen-ctrl";
    var sw = document.createElement("label");
    sw.className = "lumen-sw";
    var cb = document.createElement("input");
    cb.type = "checkbox";
    cb.checked = !!checked;
    cb.setAttribute("aria-label", labelText);
    var sl = document.createElement("span");
    sl.className = "sl";
    cb.addEventListener("change", function () { onChange(cb.checked, cb); });
    sw.appendChild(cb); sw.appendChild(sl); ctrl.appendChild(sw);
    row.appendChild(ctrl);
    return row;
  }

  function cloudClone(value) {
    return JSON.parse(JSON.stringify(value == null ? {} : value));
  }

  function cloudMakeDraft(status) {
    var providers = status.providers || {};
    var authenticated = {};
    var settings = {};
    ["local", "folder", "gdrive", "onedrive", "r2", "s3"].forEach(function (name) {
      authenticated[name] = !!(providers[name] && providers[name].authenticated);
      settings[name] = cloudClone(providers[name] && providers[name].settings || {});
    });
    return {
      provider: status.provider || "local",
      sync_activity: status.sync_activity === true,
      authenticated: authenticated,
      settings: settings,
      sign_out_provider: null,
    };
  }

  function cloudComparableDraft(draft) {
    var provider = draft.provider;
    return {
      provider: provider,
      sync_activity: !!draft.sync_activity,
      sign_out_provider: draft.sign_out_provider || null,
      settings: (provider === "folder" || provider === "r2" || provider === "s3")
        ? draft.settings[provider] || {} : {},
      authenticated: {
        gdrive: !!draft.authenticated.gdrive,
        onedrive: !!draft.authenticated.onedrive,
      },
    };
  }

  function cloudDraftDirty() {
    if (!_cloudDraft || !_cloudApplied) return false;
    return JSON.stringify(cloudComparableDraft(_cloudDraft)) !==
      JSON.stringify(cloudComparableDraft(cloudMakeDraft(_cloudApplied)));
  }

  function cloudDraftRequest() {
    var provider = _cloudDraft.provider;
    var request = {
      provider: provider,
      sync_activity: !!_cloudDraft.sync_activity,
    };
    if (_cloudDraft.sign_out_provider) request.sign_out_provider = _cloudDraft.sign_out_provider;
    if (provider === "folder") {
      request.sync_folder_path = (_cloudDraft.settings.folder || {}).sync_folder_path || "";
    } else if (provider === "r2" || provider === "s3") {
      request.credentials = cloudClone(_cloudDraft.settings[provider] || {});
      delete request.credentials.has_secret;
    }
    return request;
  }

  function cloudTextRow(labelText, value, placeholder, secret, onInput) {
    var row = document.createElement("div"); row.className = "lumen-row";
    var wrap = document.createElement("div"); wrap.className = "lumen-lblwrap";
    var label = document.createElement("div"); label.className = "lbl"; label.textContent = labelText;
    wrap.appendChild(label); row.appendChild(wrap);
    var ctrl = document.createElement("span"); ctrl.className = "lumen-ctrl";
    var input = document.createElement("input"); input.type = secret ? "password" : "text";
    input.value = value || ""; input.placeholder = placeholder || "";
    input.addEventListener("input", function () { onInput(input.value); cloudRefreshDraftActions(); });
    ctrl.appendChild(input); row.appendChild(ctrl); return row;
  }

  var _cloudActions = null;
  function cloudRefreshDraftActions() {
    if (!_cloudActions) return;
    _cloudActions.style.display = cloudDraftDirty() ? "flex" : "none";
  }

  function cloudPendingApps(body, S) {
    var title = document.createElement("div"); title.className = "lumen-sub-title";
    title.style.marginTop = "24px"; title.textContent = S.appsTitle; body.appendChild(title);
    var note = document.createElement("div"); note.className = "lumen-cloud-pending";
    var strong = document.createElement("div"); strong.className = "lbl"; strong.textContent = S.pendingTitle;
    var desc = document.createElement("div"); desc.className = "lumen-desc"; desc.textContent = S.pendingBody;
    note.appendChild(strong); note.appendChild(desc); body.appendChild(note);
  }

  function cloudRenderActions(body, S) {
    var actions = document.createElement("div"); actions.className = "lumen-cloud-actions";
    var label = document.createElement("span"); label.textContent = S.pendingTitle;
    var buttons = document.createElement("span"); buttons.className = "lumen-cloud-action-buttons";
    var cancel = document.createElement("div"); cancel.className = "lumen-cloud-btn secondary";
    cancel.textContent = S.cancelChanges;
    cancel.addEventListener("click", function () {
      call("LumenCloudDiscardPending", {}).catch(function () {}).then(function () {
        _cloudDraft = null; return cloudReload(body);
      });
    });
    var save = document.createElement("div"); save.className = "lumen-cloud-btn";
    save.textContent = S.saveRestart;
    save.addEventListener("click", function () {
      if (save.classList.contains("busy")) return;
      var source = _cloudApplied && _cloudApplied.provider || "local";
      if (source !== "local" && _cloudDraft.provider !== "local" &&
          source !== _cloudDraft.provider) {
        cloudConfirmMigration(body, S, save, source, _cloudDraft.provider);
      } else {
        cloudApplyDraft(body, S, save, false);
      }
    });
    buttons.appendChild(cancel); buttons.appendChild(save);
    actions.appendChild(label); actions.appendChild(buttons); body.appendChild(actions);
    _cloudActions = actions; cloudRefreshDraftActions();
  }

  function cloudProviderLabel(S, provider) {
    return {
      local: S.providerNone, folder: S.providerFolder, gdrive: S.providerGdrive,
      onedrive: S.providerOnedrive, r2: S.providerR2, s3: S.providerS3,
    }[provider] || provider;
  }

  function cloudApplyDraft(body, S, save, migrate) {
    save.classList.add("busy"); save.textContent = migrate ? S.migrating : S.applyBusy;
    var progress = migrate ? showProgress(S.migrationTitle) : null;
    if (progress) progress.update(S.migrating);
    var request = cloudDraftRequest();
    request.migrate = migrate === true;
    return call("LumenCloudApplyAndRestart", { json: JSON.stringify(request) })
      .then(function (raw) {
        var result; try { result = JSON.parse(raw); } catch (e) {}
        if (!result || !result.success) throw new Error(result && result.error || "apply failed");
      })
      .catch(function (e) {
        if (progress) progress.close();
        save.classList.remove("busy"); save.textContent = S.saveRestart;
        aboutModal(S.pendingTitle, S.saveFail + (e && e.message ? e.message : e), S.syncRestartOk);
      });
  }

  function cloudConfirmMigration(body, S, save, source, destination) {
    injectStyles();
    var back = document.createElement("div"); back.className = "lumen-modal-back";
    var card = document.createElement("div"); card.className = "lumen-modal";
    var title = document.createElement("div"); title.className = "mt";
    title.textContent = S.migrationTitle;
    var copy = document.createElement("div"); copy.className = "mb";
    copy.textContent = S.migrationBody
      .replace("{source}", cloudProviderLabel(S, source))
      .replace("{destination}", cloudProviderLabel(S, destination));
    var row = document.createElement("div"); row.className = "mrow";
    var close = function () { if (back.parentNode) back.remove(); };
    var cancel = document.createElement("button"); cancel.className = "lumen-mbtn";
    cancel.textContent = S.cancelChanges; cancel.addEventListener("click", close);
    var skip = document.createElement("button"); skip.className = "lumen-mbtn";
    skip.textContent = S.switchWithoutMigration;
    skip.addEventListener("click", function () { close(); cloudApplyDraft(body, S, save, false); });
    var move = document.createElement("button"); move.className = "lumen-mbtn primary";
    move.textContent = S.migrateAndContinue;
    move.addEventListener("click", function () { close(); cloudApplyDraft(body, S, save, true); });
    row.appendChild(cancel); row.appendChild(skip); row.appendChild(move);
    card.appendChild(title); card.appendChild(copy); card.appendChild(row); back.appendChild(card);
    (document.body || document.documentElement).appendChild(back);
  }

  function cloudRenderProviderSettings(body, S, provider) {
    var current = _cloudDraft.settings[provider] || (_cloudDraft.settings[provider] = {});
    if (provider === "folder") {
      body.appendChild(cloudTextRow(S.folderPath, current.sync_folder_path,
        "/mnt/cloud-saves", false, function (value) { current.sync_folder_path = value; }));
      var hint = document.createElement("div"); hint.className = "lumen-desc";
      hint.textContent = S.folderPathHint; body.appendChild(hint); return;
    }
    if (provider !== "r2" && provider !== "s3") return;
    if (provider === "r2") {
      body.appendChild(cloudTextRow(S.accountId, current.account_id, "", false,
        function (value) { current.account_id = value; }));
    }
    if (provider === "s3") {
      body.appendChild(cloudTextRow(S.endpoint, current.endpoint, "s3.example.com", false,
        function (value) { current.endpoint = value; }));
      body.appendChild(cloudTextRow(S.region, current.region, "us-east-1", false,
        function (value) { current.region = value; }));
    }
    body.appendChild(cloudTextRow(S.accessKey, current.access_key_id, "", false,
      function (value) { current.access_key_id = value; }));
    body.appendChild(cloudTextRow(S.secretKey, "", current.has_secret ? S.secretStored : "", true,
      function (value) { current.secret_access_key = value; }));
    body.appendChild(cloudTextRow(S.bucket, current.bucket, "", false,
      function (value) { current.bucket = value; }));
    body.appendChild(cloudTextRow(S.keyPrefix, current.key_prefix, "cloudredirect/", false,
      function (value) { current.key_prefix = value; }));
    if (provider === "r2") {
      body.appendChild(cloudTextRow(S.r2Endpoint, current.endpoint,
        "<account>.r2.cloudflarestorage.com", false,
        function (value) { current.endpoint = value; }));
      return;
    }
    var advanced = document.createElement("div"); advanced.className = "lumen-sub-title";
    advanced.style.marginTop = "20px"; advanced.textContent = S.advancedSettings;
    body.appendChild(advanced);
    body.appendChild(cloudToggleRow(S.s3SignPayload, S.s3SignPayloadDesc,
      current.sign_payload === true, function (on) {
        current.sign_payload = on; cloudRefreshDraftActions();
      }));
    body.appendChild(cloudToggleRow(S.s3AllowInsecureHttp, S.s3AllowInsecureHttpDesc,
      current.allow_insecure_http === true, function (on) {
        current.allow_insecure_http = on; cloudRefreshDraftActions();
      }));
    body.appendChild(cloudToggleRow(S.s3AllowInsecureTls, S.s3AllowInsecureTlsDesc,
      current.allow_insecure_tls === true, function (on) {
        current.allow_insecure_tls = on; cloudRefreshDraftActions();
      }));
    body.appendChild(cloudTextRow(S.s3CaCertPath, current.ca_cert_path,
      "/path/to/ca.pem", false, function (value) { current.ca_cert_path = value; }));
  }

  // Draw the tab from the applied status plus the in-memory draft.
  function cloudRender(body, S, status) {
    cloudStopAuthPoll();
    cloudStopImportPoll();
    body.textContent = "";
    _cloudApplied = status;
    if (!_cloudDraft) _cloudDraft = cloudMakeDraft(status);

    var note = document.createElement("div");
    note.className = "lumen-note";
    note.textContent = S.intro;
    body.appendChild(note);

    var provider = _cloudDraft.provider;
    var signedIn = !!_cloudDraft.authenticated[provider];

    // ── provider select ──────────────────────────────────────────────────
    var prow = document.createElement("div");
    prow.className = "lumen-row";
    var pwrap = document.createElement("div");
    pwrap.className = "lumen-lblwrap";
    var plbl = document.createElement("div");
    plbl.className = "lbl";
    plbl.textContent = S.provider;
    pwrap.appendChild(plbl);
    prow.appendChild(pwrap);
    var pctrl = document.createElement("span");
    pctrl.className = "lumen-ctrl";
    var sel = document.createElement("select");
    [["local", S.providerNone], ["folder", S.providerFolder],
     ["gdrive", S.providerGdrive], ["onedrive", S.providerOnedrive],
     ["r2", S.providerR2], ["s3", S.providerS3]]
      .forEach(function (opt) {
        var o = document.createElement("option");
        o.value = opt[0];
        o.textContent = opt[1];
        if (opt[0] === provider) o.selected = true;
        sel.appendChild(o);
      });
    sel.addEventListener("change", function () {
      if (_cloudDraft.sign_out_provider) {
        var signedOut = _cloudDraft.sign_out_provider;
        var appliedProvider = _cloudApplied.providers && _cloudApplied.providers[signedOut];
        _cloudDraft.authenticated[signedOut] = !!(appliedProvider && appliedProvider.authenticated);
      }
      _cloudDraft.provider = sel.value;
      _cloudDraft.sign_out_provider = null;
      cloudRender(body, S, status);
    });
    pctrl.appendChild(sel);
    prow.appendChild(pctrl);
    body.appendChild(prow);

    // ── sign-in section (only for cloud providers) ───────────────────────
    if (provider === "local") {
      var ln = document.createElement("div");
      ln.className = "lumen-desc";
      ln.style.marginTop = "8px";
      ln.textContent = S.localNote;
      body.appendChild(ln);
    } else if (provider === "gdrive" || provider === "onedrive") {

    var srow = document.createElement("div");
    srow.className = "lumen-row";
    var swrap = document.createElement("div");
    swrap.className = "lumen-lblwrap";
    var stat = document.createElement("div");
    stat.className = "lbl";
    stat.id = "lumen-cloud-status";
    stat.textContent = signedIn ? S.statusSignedIn : S.statusNotSignedIn;
    swrap.appendChild(stat);
    srow.appendChild(swrap);
    var sctrl = document.createElement("span");
    sctrl.className = "lumen-ctrl";
    var btn = document.createElement("div");
    btn.className = signedIn ? "lumen-cloud-btn secondary" : "lumen-cloud-btn";
    btn.textContent = signedIn ? S.signOut : S.signIn;
    btn.addEventListener("click", function () {
      if (signedIn) {
        _cloudDraft.sign_out_provider = provider;
        _cloudDraft.authenticated[provider] = false;
        _cloudDraft.provider = "local";
        cloudRender(body, S, status);
      } else {
        cloudStartSignIn(body, S, provider, stat, status);
      }
    });
    sctrl.appendChild(btn);
    srow.appendChild(sctrl);
    body.appendChild(srow);

    } else {
      cloudRenderProviderSettings(body, S, provider);
    }

    if (provider !== "local") {
    var st = document.createElement("div");
    st.className = "lumen-sub-title";
    st.style.marginTop = "24px";
    st.textContent = S.statsTitle;
    body.appendChild(st);
    body.appendChild(cloudToggleRow(S.syncActivity, S.syncActivityDesc,
      _cloudDraft.sync_activity, function (on) {
        _cloudDraft.sync_activity = on; cloudRefreshDraftActions();
      }));
    }

    cloudRenderActions(body, S);
    if (cloudDraftDirty()) { cloudPendingApps(body, S); return Promise.resolve(); }
    cloudRenderBackupSection(body, S, status);
    return cloudRenderAppsSection(body, S, status);
  }

  function cloudBytesToBase64(bytes) {
    var binary = "";
    for (var offset = 0; offset < bytes.length; offset += 0x8000) {
      binary += String.fromCharCode.apply(null, bytes.subarray(offset, offset + 0x8000));
    }
    return btoa(binary);
  }

  function cloudParseRpcJson(raw) {
    var parsed;
    try { parsed = JSON.parse(raw); } catch (e) {}
    if (!parsed || parsed.success !== true) {
      var err = new Error((parsed && parsed.error) || "request failed");
      if (parsed && parsed.code) err.code = parsed.code;
      throw err;
    }
    return parsed;
  }

  function cloudConflictReasonText(S, reason) {
    if (reason === "equal_timestamp") return S.importConflictEqualTs;
    if (reason === "missing_timestamp") return S.importConflictMissingTs;
    if (reason === "missing_existing_sha") return S.importConflictMissingSha;
    if (reason === "local_cloud_diverged") return S.importConflictDiverged;
    return S.importConflictUnknown;
  }

  function cloudFormatImportProgress(S, progress) {
    progress = progress || {};
    var phase = progress.phase || "scanning";
    var done = Number(progress.done) || 0;
    var total = Number(progress.total) || 0;
    var pct = total > 0 ? Math.min(99, Math.max(0, Math.floor((done * 100) / total))) : null;
    var label;
    if (phase === "connecting") label = S.importConnecting;
    else if (phase === "validating") {
      label = S.importValidating.replace("{done}", String(done)).replace("{total}", String(total));
    } else if (phase === "importing") {
      label = S.importImporting.replace("{done}", String(done)).replace("{total}", String(total));
    } else if (phase === "publishing") {
      label = S.importPublishing.replace("{appid}", String(progress.app_id || ""));
    } else {
      label = S.importScanning;
    }
    var parts = [];
    if ((Number(progress.files_imported) || 0) > 0) {
      parts.push(S.importStatImported + ": " + progress.files_imported);
    }
    if ((Number(progress.files_skipped_identical) || 0) > 0) {
      parts.push(S.importStatSkipped + ": " + progress.files_skipped_identical);
    }
    if ((Number(progress.files_preserved_newer) || 0) > 0) {
      parts.push(S.importStatPreserved + ": " + progress.files_preserved_newer);
    }
    if ((Number(progress.files_conflict) || 0) > 0) {
      parts.push(S.importStatConflicts + ": " + progress.files_conflict);
    }
    if ((Number(progress.files_invalid) || 0) > 0) {
      parts.push(S.importStatErrors + ": " + progress.files_invalid);
    }
    if (progress.file) {
      parts.push(progress.file);
    }
    return { label: label, meta: parts.join(" \u2022 "), percent: pct };
  }

  function cloudShowImportProgress(S, onCancel) {
    if (typeof injectStyles === "function") injectStyles();
    var back = document.createElement("div");
    back.className = "lumen-modal-back";
    var card = document.createElement("div");
    card.className = "lumen-modal";
    var title = document.createElement("div");
    title.className = "mt";
    title.textContent = S.importProgressTitle;
    var msg = document.createElement("div");
    msg.className = "mb";
    msg.style.marginBottom = "8px";
    msg.textContent = S.importPreparing;
    var bar = document.createElement("div");
    bar.className = "lumen-cloud-progress-bar";
    var fill = document.createElement("div");
    fill.className = "lumen-cloud-progress-fill indeterminate";
    bar.appendChild(fill);
    var meta = document.createElement("div");
    meta.className = "lumen-cloud-progress-meta";
    var row = document.createElement("div");
    row.className = "mrow";
    var cancelBtn = document.createElement("button");
    cancelBtn.type = "button";
    cancelBtn.className = "lumen-mbtn focusable";
    cancelBtn.textContent = S.importCancel;
    cancelBtn.addEventListener("click", function () {
      cancelBtn.disabled = true;
      if (typeof onCancel === "function") onCancel();
    });
    row.appendChild(cancelBtn);
    card.appendChild(title);
    card.appendChild(msg);
    card.appendChild(bar);
    card.appendChild(meta);
    card.appendChild(row);
    back.appendChild(card);
    (document.body || document.documentElement).appendChild(back);
    var releaseFocus = typeof trapModalFocus === "function"
      ? trapModalFocus(back, function () { if (!cancelBtn.disabled) cancelBtn.click(); }) : null;
    return {
      update: function (text, percent, metaText) {
        msg.textContent = text || "";
        meta.textContent = metaText || "";
        if (typeof percent === "number" && isFinite(percent)) {
          fill.classList.remove("indeterminate");
          fill.style.width = Math.max(0, Math.min(100, percent)) + "%";
        } else {
          fill.classList.add("indeterminate");
          fill.style.width = "";
        }
      },
      close: function () {
        if (releaseFocus) { releaseFocus(); releaseFocus = null; }
        if (back.parentNode) back.remove();
      },
    };
  }

  function cloudShowImportResult(S, result, onClose) {
    result = result || {};
    if (typeof injectStyles === "function") injectStyles();
    var conflicts = Array.isArray(result.conflicts) ? result.conflicts : [];
    var errors = Array.isArray(result.errors) ? result.errors : [];
    var imported = Number(result.files_imported) || 0;
    var skipped = Number(result.files_skipped_identical) || 0;
    var preserved = Number(result.files_preserved_newer) || 0;
    var conflictCount = Number(result.files_conflict) || conflicts.length;
    var errorCount = (Number(result.files_invalid) || 0) + (Number(result.files_failed) || 0);
    var hasErrors = result.success === false || errorCount > 0 || errors.length > 0;

    var back = document.createElement("div");
    back.className = "lumen-modal-back";
    var card = document.createElement("div");
    card.className = "lumen-modal lumen-cloud-import-modal";

    var title = document.createElement("div");
    title.className = "mt";
    if (hasErrors && imported === 0 && skipped === 0 && preserved === 0 && conflictCount === 0) {
      title.textContent = S.importResultFailedTitle;
    } else if (hasErrors) {
      title.textContent = S.importResultErrorsTitle;
    } else if (conflictCount > 0) {
      title.textContent = S.importResultConflictsTitle;
    } else {
      title.textContent = S.importResultTitle;
    }
    card.appendChild(title);

    var scroll = document.createElement("div");
    scroll.className = "lumen-cloud-import-scroll";

    var stats = document.createElement("div");
    stats.className = "lumen-cloud-import-stats";
    var statItems = [
      [S.importStatImported, String(imported)],
      [S.importStatSkipped, String(skipped)],
      [S.importStatPreserved, String(preserved)],
      [S.importStatConflicts, String(conflictCount)],
    ];
    if (hasErrors || errorCount > 0) {
      statItems.push([S.importStatErrors, String(errorCount || errors.length)]);
    }
    statItems.forEach(function (pair) {
      var box = document.createElement("div");
      box.className = "lumen-import-stat";
      var lbl = document.createElement("span");
      lbl.textContent = pair[0];
      var val = document.createElement("strong");
      val.textContent = pair[1];
      box.appendChild(lbl);
      box.appendChild(val);
      stats.appendChild(box);
    });
    scroll.appendChild(stats);

    var meta = document.createElement("div");
    meta.className = "lumen-cloud-import-meta";
    meta.textContent = S.importSummaryMeta
      .replace("{apps}", String(Number(result.apps_total) || 0))
      .replace("{bytes}", cloudFormatSize(result.bytes_imported));
    scroll.appendChild(meta);

    if (conflicts.length > 0) {
      var cSec = document.createElement("div");
      cSec.className = "lumen-cloud-import-section";
      if (typeof addLine === "function") {
        addLine(cSec, S.importConflictsNotice, "advanced", "!");
      } else {
        var cNote = document.createElement("div");
        cNote.className = "lumen-line advanced";
        cNote.textContent = S.importConflictsNotice;
        cSec.appendChild(cNote);
      }
      var cList = document.createElement("div");
      cList.className = "lumen-cloud-import-list";
      conflicts.forEach(function (c) {
        var item = document.createElement("div");
        item.className = "lumen-cloud-import-row conflict";
        var head = document.createElement("div");
        head.className = "lumen-cloud-import-row-head";
        var appLabel = c.app_id ? ("App " + c.app_id) : "";
        head.textContent = (appLabel ? appLabel + " \u2022 " : "") + (c.file || "");
        var detail = document.createElement("div");
        detail.className = "lumen-cloud-import-row-detail";
        var parts = [cloudConflictReasonText(S, c.reason)];
        if (c.existing_sha) parts.push("local/cloud: " + String(c.existing_sha).slice(0, 8));
        if (c.backup_sha) parts.push("ZIP: " + String(c.backup_sha).slice(0, 8));
        detail.textContent = parts.join(" \u2022 ");
        item.appendChild(head);
        item.appendChild(detail);
        cList.appendChild(item);
        var numApp = Number(c.app_id);
        if (numApp > 0 && numApp < 0x80000000 && typeof fetchAppName === "function") {
          fetchAppName(numApp).then(function (name) {
            if (name) head.textContent = name + " (" + numApp + ") \u2022 " + (c.file || "");
          }).catch(function () {});
        }
      });
      cSec.appendChild(cList);
      scroll.appendChild(cSec);
    }

    if (errors.length > 0) {
      var eSec = document.createElement("div");
      eSec.className = "lumen-cloud-import-section";
      if (typeof addLine === "function") {
        addLine(eSec, S.importErrorsNotice, "danger", "!");
      } else {
        var eNote = document.createElement("div");
        eNote.className = "lumen-line danger";
        eNote.textContent = S.importErrorsNotice;
        eSec.appendChild(eNote);
      }
      var eList = document.createElement("div");
      eList.className = "lumen-cloud-import-list";
      errors.forEach(function (e) {
        var item = document.createElement("div");
        item.className = "lumen-cloud-import-row error";
        var head = document.createElement("div");
        head.className = "lumen-cloud-import-row-head";
        var prefix = e.app_id ? ("App " + e.app_id + (e.file ? " \u2022 " + e.file : "")) : (e.file || e.code || "");
        head.textContent = prefix || S.importResultFailedTitle;
        var detail = document.createElement("div");
        detail.className = "lumen-cloud-import-row-detail";
        detail.textContent = e.message || e.code || "";
        item.appendChild(head);
        item.appendChild(detail);
        eList.appendChild(item);
      });
      eSec.appendChild(eList);
      scroll.appendChild(eSec);
    }

    card.appendChild(scroll);

    var row = document.createElement("div");
    row.className = "mrow";
    var releaseFocus = null;
    var close = function () {
      if (releaseFocus) { releaseFocus(); releaseFocus = null; }
      if (back.parentNode) back.remove();
      if (typeof onClose === "function") onClose();
    };
    var okBtn = document.createElement("button");
    okBtn.type = "button";
    okBtn.className = "lumen-mbtn primary focusable";
    okBtn.textContent = S.importClose;
    okBtn.addEventListener("click", close);
    back.addEventListener("click", function (e) { if (e.target === back) close(); });
    row.appendChild(okBtn);
    card.appendChild(row);
    back.appendChild(card);
    (document.body || document.documentElement).appendChild(back);
    if (typeof trapModalFocus === "function") releaseFocus = trapModalFocus(back, close);
  }

  function cloudUploadBackupFile(session, file, chunkSize, isCancelled, onProgress) {
    chunkSize = Number(chunkSize) || (192 * 1024);
    var offset = 0;
    var chunk = 0;
    var next = function () {
      if (isCancelled()) return Promise.reject(new Error("cancelled"));
      if (offset >= file.size) return Promise.resolve();
      var end = Math.min(offset + chunkSize, file.size);
      return file.slice(offset, end).arrayBuffer().then(function (buffer) {
        if (isCancelled()) throw new Error("cancelled");
        return call("LumenCloudImportChunk", { json: JSON.stringify({
          session: session,
          chunk: chunk,
          data: cloudBytesToBase64(new Uint8Array(buffer)),
          final: end === file.size,
        }) });
      }).then(cloudParseRpcJson).then(function () {
        offset = end;
        chunk += 1;
        if (onProgress) onProgress(offset, file.size);
        return next();
      });
    };
    return next();
  }

  function cloudStartBackupImport(body, S, file) {
    if (!file || !/\.zip$/i.test(file.name || "") || !(file.size > 0)) {
      cloudShowImportResult(S, {
        success: false,
        errors: [{ code: "invalid_file", message: S.importInvalidFile }],
      });
      return Promise.resolve();
    }

    cloudStopImportPoll();
    var session = null;
    var cancelled = false;
    var finished = false;
    var prog = cloudShowImportProgress(S, function () {
      cancelled = true;
      cloudStopImportPoll();
      prog.close();
      if (session) {
        call("LumenCloudImportCancel", { json: JSON.stringify({ session: session }) }).catch(function () {});
      }
    });

    function handleFatal(err) {
      if (finished) return;
      finished = true;
      cloudStopImportPoll();
      prog.close();
      if (cancelled) return;
      if (session) {
        call("LumenCloudImportCancel", { json: JSON.stringify({ session: session }) }).catch(function () {});
      }
      var message = (err && err.message) ? err.message : String(err || "");
      cloudShowImportResult(S, {
        success: false,
        errors: [{ code: (err && err.code) || "import_error", message: S.importFail + message }],
      });
    }

    function pollNext() {
      if (cancelled || finished) return Promise.resolve();
      return new Promise(function (resolve) {
        _cloudImportTimer = setTimeout(function () {
          _cloudImportTimer = null;
          if (cancelled || finished) { resolve(); return; }
          call("LumenCloudImportPoll", { json: JSON.stringify({ session: session }) })
            .then(cloudParseRpcJson)
            .then(function (resp) {
              if (cancelled || finished) { resolve(); return; }
              if (resp.status === "running") {
                var view = cloudFormatImportProgress(S, resp.progress);
                prog.update(view.label, view.percent, view.meta);
                return pollNext().then(resolve);
              }
              finished = true;
              cloudStopImportPoll();
              prog.close();
              var result = resp.result || { success: resp.status === "done" };
              var shouldReload = (Number(result.files_imported) || 0) > 0;
              cloudShowImportResult(S, result, function () {
                if (shouldReload && body) cloudReload(body);
              });
              resolve();
            })
            .catch(function (err) { handleFatal(err); resolve(); });
        }, 250);
      });
    }

    prog.update(S.importPreparing, null, file.name);
    return call("LumenCloudImportBegin", {
      json: JSON.stringify({ name: file.name, size: file.size }),
    })
      .then(cloudParseRpcJson)
      .then(function (start) {
        session = start.session;
        prog.update(S.importUploading.replace("{file}", file.name).replace("{percent}", "0"), 0, "");
        return cloudUploadBackupFile(session, file, start.chunk_size, function () { return cancelled; },
          function (received, total) {
            var pct = total > 0 ? Math.min(100, Math.floor((received * 100) / total)) : 100;
            prog.update(
              S.importUploading.replace("{file}", file.name).replace("{percent}", String(pct)),
              pct,
              cloudFormatSize(received) + " / " + cloudFormatSize(total)
            );
          });
      })
      .then(function () {
        if (cancelled) return;
        prog.update(S.importScanning, null, "");
        return call("LumenCloudImportStart", { json: JSON.stringify({ session: session }) })
          .then(cloudParseRpcJson);
      })
      .then(function () {
        if (cancelled) return;
        return pollNext();
      })
      .catch(function (err) {
        if (!cancelled) handleFatal(err);
      });
  }

  function cloudRenderBackupSection(body, S, status) {
    var title = document.createElement("div");
    title.className = "lumen-sub-title";
    title.style.marginTop = "24px";
    title.textContent = S.importBackupTitle;
    body.appendChild(title);

    var provider = (status && status.provider) || "local";
    var ready = provider === "local" || (status && status.authenticated === true);

    var row = document.createElement("div");
    row.className = "lumen-row";
    var wrap = document.createElement("div");
    wrap.className = "lumen-lblwrap";
    var lbl = document.createElement("div");
    lbl.className = "lbl";
    lbl.textContent = S.importBackupBtn;
    var desc = document.createElement("div");
    desc.className = "lumen-desc";
    desc.textContent = ready ? S.importBackupDesc : S.importBackupNeedAuth;
    wrap.appendChild(lbl);
    wrap.appendChild(desc);
    row.appendChild(wrap);

    var ctrl = document.createElement("span");
    ctrl.className = "lumen-ctrl";
    var btn = document.createElement("button");
    btn.type = "button";
    btn.className = "lumen-cloud-btn secondary";
    btn.textContent = S.importBackupBtn;
    btn.disabled = !ready;

    var fileIn = document.createElement("input");
    fileIn.type = "file";
    fileIn.accept = ".zip,application/zip";
    fileIn.style.display = "none";

    btn.addEventListener("click", function () {
      if (btn.disabled) return;
      fileIn.value = "";
      fileIn.click();
    });
    fileIn.addEventListener("change", function () {
      var picked = fileIn.files && fileIn.files[0];
      if (!picked) return;
      cloudStartBackupImport(body, S, picked);
    });

    ctrl.appendChild(btn);
    ctrl.appendChild(fileIn);
    row.appendChild(ctrl);
    body.appendChild(row);
  }

  function cloudFormatSize(bytes) {
    bytes = Number(bytes) || 0;
    if (bytes < 1024) return bytes + " B";
    var u = ["KB", "MB", "GB", "TB"], i = -1, v = bytes;
    do { v /= 1024; i++; } while (v >= 1024 && i < u.length - 1);
    return (v >= 10 ? Math.round(v) : Math.round(v * 10) / 10) + " " + u[i];
  }

  function cloudBadgeKind(app, resolved) {
    if (!resolved) return "checking";
    if (app.local && app.remote) return "both";
    return app.remote ? "cloud" : "local";
  }

  // Presence in both places is deliberately neutral: it does not prove equal
  // CNs/manifests and must never be presented as "Synced".
  function cloudBadge(S, app, resolved) {
    var b = document.createElement("span");
    b.className = "lumen-capsule-badge";
    if (!resolved) {
      b.classList.add("b-checking");
      var sp = document.createElement("span"); sp.className = "lumen-spin";
      var ct = document.createElement("span"); ct.textContent = S.badgeChecking;
      b.appendChild(sp); b.appendChild(ct);
      return b;
    }
    var dot = document.createElement("span"); dot.className = "d";
    var txt = document.createElement("span");
    var loc = cloudBadgeKind(app, resolved);
    if (loc === "both") { b.classList.add("b-both"); txt.textContent = S.badgeBoth; }
    else if (loc === "cloud") { b.classList.add("b-cloud"); txt.textContent = S.badgeCloud; }
    else { b.classList.add("b-local"); txt.textContent = S.badgeLocal; }
    b.appendChild(dot); b.appendChild(txt);
    return b;
  }

  function cloudGameKey(app) {
    return app.appid >= 0x80000000 ? app.account + ":" + app.appid : String(app.appid);
  }

  function cloudFormatTemplate(template, vars) {
    return String(template || "").replace(/\{(\w+)\}/g, function (_, k) {
      return vars && vars[k] != null ? String(vars[k]) : "";
    });
  }

  function cloudShortcutErrorText(S, code) {
    if (code === "invalid_path") return S.gameInvalidPath;
    if (code === "duplicate_cloud_id") return S.gameDuplicateCloudId;
    if (code === "invalid_cloud_name") return S.gameInvalidCloudName;
    if (code === "invalid_cloud_id") return S.gameInvalidCloudId;
    return code;
  }

  function cloudAppControls(card, S, app, onSaved, linkOptions) {
    var error = document.createElement("div");
    error.className = "lumen-err";
    var path, cloudNameInput, linkSelect, save, checkbox;
    var initialCloudName = app.cloud_name || app.name || "";
    function setDisabled(disabled) {
      if (checkbox) checkbox.disabled = disabled;
      if (path) path.disabled = disabled;
      if (cloudNameInput) cloudNameInput.disabled = disabled;
      if (linkSelect) linkSelect.disabled = disabled;
      if (save) save.disabled = disabled;
    }
    function persist(enabled, control, withDetails) {
      var args = { appid: app.appid, shortcut: app.shortcut === true, enabled: enabled };
      if (app.shortcut) {
        args.account = app.account;
        if (withDetails) {
          args.path = path.value;
          var selectedLink = linkSelect && linkSelect.value ? Number(linkSelect.value) : 0;
          var editedName = cloudNameInput ? cloudNameInput.value.trim() : "";
          var nameChanged = cloudNameInput && editedName !== initialCloudName.trim();
          if (selectedLink) {
            var chosen = (linkOptions || []).find(function (opt) { return opt.appid === selectedLink; });
            args.cloud_id = selectedLink;
            if (chosen && chosen.shortcut_key) args.cloud_key = chosen.shortcut_key;
            if (chosen && chosen.shortcut_name) args.cloud_name = chosen.shortcut_name;
          } else if (nameChanged) {
            args.cloud_name = editedName;
          } else if (app.legacy_suggested) {
            args.cloud_id = app.appid;
          }
        }
      }
      setDisabled(true);
      if (control) control.disabled = true;
      error.textContent = "";
      call("LumenCloudSetGame", { json: JSON.stringify(args) }).then(function (raw) {
        var result = JSON.parse(raw);
        if (!result.success || !result.game) throw new Error(result.error || S.gameSync);
        onSaved(result.game);
      }).catch(function (err) {
        error.textContent = S.saveFail + cloudShortcutErrorText(S, err.message);
        (checkbox || control).checked = app.enabled === true;
      }).finally(function () {
        setDisabled(false);
        if (control) control.disabled = false;
      });
    }
    var toggle = cloudToggleRow(S.gameSync, "", app.enabled === true, function (value, control) {
      persist(value, control, value);
    });
    checkbox = toggle.querySelector && toggle.querySelector("input");
    toggle.classList.add("lumen-cloud-game-toggle");
    card.appendChild(toggle);
    if (app.shortcut) {
      var label = document.createElement("label");
      label.className = "lumen-cloud-game-path";
      var caption = document.createElement("span");
      caption.textContent = S.gameSaveFolder;
      label.appendChild(caption);
      path = document.createElement("input");
      path.type = "text";
      path.className = "lumen-cloud-search";
      path.placeholder = S.gamePathPlaceholder;
      path.value = app.path || "";
      label.appendChild(path);
      card.appendChild(label);

      var nameLabel = document.createElement("label");
      nameLabel.className = "lumen-cloud-game-path";
      var nameCaption = document.createElement("span");
      nameCaption.textContent = S.gameCloudName;
      nameLabel.appendChild(nameCaption);
      cloudNameInput = document.createElement("input");
      cloudNameInput.type = "text";
      cloudNameInput.className = "lumen-cloud-search";
      cloudNameInput.placeholder = S.gameCloudNamePlaceholder;
      cloudNameInput.value = initialCloudName;
      nameLabel.appendChild(cloudNameInput);
      card.appendChild(nameLabel);

      if (Array.isArray(linkOptions) && linkOptions.length > 0) {
        var linkLabel = document.createElement("label");
        linkLabel.className = "lumen-cloud-game-path";
        var linkCaption = document.createElement("span");
        linkCaption.textContent = S.gameLinkCloud;
        linkLabel.appendChild(linkCaption);
        linkSelect = document.createElement("select");
        linkSelect.className = "lumen-cloud-acctsel";
        var defOpt = document.createElement("option");
        defOpt.value = "";
        defOpt.textContent = S.gameLinkCloudDefault;
        linkSelect.appendChild(defOpt);
        linkOptions.forEach(function (opt) {
          var o = document.createElement("option");
          o.value = String(opt.appid);
          o.textContent = opt.shortcut_name
            ? cloudFormatTemplate(S.gameLinkCloudNamed, { name: opt.shortcut_name, id: opt.appid })
            : cloudFormatTemplate(S.gameLinkCloudLegacy, { id: opt.appid });
          linkSelect.appendChild(o);
        });
        linkSelect.value = "";
        linkSelect.addEventListener("change", function () {
          if (linkSelect.value && path.value.trim()) {
            persist(app.enabled === true, linkSelect, true);
          }
        });
        linkLabel.appendChild(linkSelect);
        card.appendChild(linkLabel);
      }

      save = document.createElement("button");
      save.type = "button";
      save.className = "lumen-cloud-btn secondary";
      save.textContent = S.gameSaveShortcut || S.gameSavePath;
      save.addEventListener("click", function () { persist(app.enabled === true, save, true); });
      card.appendChild(save);
      if (app.path) {
        var restart = document.createElement("div");
        restart.className = "lumen-desc lumen-cloud-game-launch";
        restart.textContent = S.gamePathChangeHint;
        card.appendChild(restart);
      }
      if (app.enabled) {
        var sync = document.createElement("div");
        sync.className = "lumen-desc lumen-cloud-game-launch";
        sync.textContent = S.gameNativeCloudHint;
        card.appendChild(sync);
      }
    }
    card.appendChild(error);
  }

  var CLOUD_GAME_PLACEHOLDER = "data:image/svg+xml," + encodeURIComponent(
    '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 92 43"><rect width="92" height="43" fill="#252c36"/>' +
    '<path d="M39 16h14a6 6 0 0 1 6 5l1 5a3 3 0 0 1-5 3l-4-4H41l-4 4a3 3 0 0 1-5-3l1-5a6 6 0 0 1 6-5z" fill="none" stroke="#9fb3c4" stroke-width="1.5"/>' +
    '<path d="M38 21h6m-3-3v6m12-3h1m2-2h1" stroke="#9fb3c4" stroke-width="1.5"/></svg>');

  function cloudAppCard(S, app, resolved, onSaved, loadShortcutArt, linkOptions) {
    var card = document.createElement("div");
    card.className = "lumen-game";
    var head = document.createElement("div");
    head.className = "lumen-game-head";
    head.style.cursor = "default";

    var cap = document.createElement("img");
    cap.className = "lumen-cap";
    cap.loading = "lazy"; cap.decoding = "async"; cap.alt = "";
    if (app.appid >= 0x80000000) {
      cap.src = CLOUD_GAME_PLACEHOLDER;
      cap.addEventListener("error", function () {
        if (cap.src !== CLOUD_GAME_PLACEHOLDER) cap.src = CLOUD_GAME_PLACEHOLDER;
      });
      cap.addEventListener("load", function () {
        // Keep square shortcut icons intact inside the shared landscape slot.
        cap.style.objectFit = cap.naturalWidth <= cap.naturalHeight * 1.25 ? "contain" : "cover";
      });
      if (app.shortcut) loadShortcutArt(app, cap);
    } else if (typeof loadCapsule === "function") loadCapsule(app.appid, cap);

    var meta = document.createElement("div");
    meta.className = "lumen-game-meta";
    var nm = document.createElement("div");
    nm.className = "lumen-game-name";
    nm.textContent = app.name || ("App " + app.appid);
    var sub = document.createElement("div");
    sub.className = "lumen-game-sub";
    var kindLabel = app.appid >= 0x80000000
      ? S.gameNonSteam
      : (app.owned === true ? S.gameOwned : "");
    sub.textContent = (kindLabel ? kindLabel + " \u00b7 " : "") + "ID: " + app.appid;
    if (app.shortcut && app.cloud_id && app.cloud_id !== app.appid) {
      sub.textContent += " \u00b7 " + S.gameCloudIdLabel + ": " + app.cloud_id +
        (app.legacy_id && app.cloud_id_pinned ? " (" + S.gameLegacyIdTag + ")" : "");
    } else if (app.shortcut && app.legacy_id && app.cloud_id_pinned) {
      sub.textContent += " (" + S.gameLegacyIdTag + ")";
    }
    if (app.statsKnown !== false) {
      sub.textContent += " \u2022 " + (app.files || 0) + " " + S.appsFiles
        + " \u2022 " + cloudFormatSize(app.size);
    }
    meta.appendChild(nm); meta.appendChild(sub);

    head.appendChild(cap);
    head.appendChild(meta);
    if ((app.files || 0) > 0 || app.remote) head.appendChild(cloudBadge(S, app, resolved));
    card.appendChild(head);
    if (app.appid <= 0xffffff || app.shortcut) cloudAppControls(card, S, app, onSaved, linkOptions);

    if (!app.name && app.appid < 0x80000000 && typeof fetchAppName === "function") {
      fetchAppName(app.appid).then(function (n) { if (n) nm.textContent = n; }).catch(function () {});
    }
    return card;
  }

  // Merge local scanner records with provider records for one Steam account.
  // Local figures take precedence; only remote-only games use provider stats.
  function cloudMergeApps(allApps, remoteSet, account) {
    var localList = allApps.filter(function (a) {
      return account == null || a.account === account;
    });
    var localIds = {};
    var out = localList.map(function (a) {
      localIds[a.appid] = true;
      return {
        appid: a.appid,
        account: a.account,
        files: a.files,
        size: a.size,
        statsKnown: true,
        local: true,
        remote: !!(remoteSet && remoteSet[a.appid]),
      };
    });
    if (remoteSet) {
      Object.keys(remoteSet).forEach(function (idStr) {
        var id = Number(idStr);
        if (!localIds[id]) {
          var remote = remoteSet[idStr] || {};
          var statsKnown = remote.statsKnown === true
            || remote.files != null || remote.size != null;
          out.push({
            appid: id,
            account: account,
            files: statsKnown ? (Number(remote.files) || 0) : null,
            size: statsKnown ? (Number(remote.size) || 0) : null,
            statsKnown: statsKnown,
            local: false,
            remote: true,
          });
        }
      });
    }
    return out;
  }

  function cloudAppsResolved(account, remoteResults) {
    return account == null || remoteResults[account] !== undefined;
  }

  function cloudRemoteSet(records) {
    var set = {};
    (Array.isArray(records) ? records : []).forEach(function (record) {
      var item = typeof record === "object" && record !== null ? record : { appid: record };
      var id = Number(item.appid);
      if (!id) return;
      var statsKnown = item.files != null || item.size != null;
      set[id] = {
        appid: id,
        files: statsKnown ? (Number(item.files) || 0) : null,
        size: statsKnown ? (Number(item.size) || 0) : null,
        statsKnown: statsKnown,
      };
    });
    return set;
  }

  // Render the games list into its own section under the settings. Fetches the
  // unified app list (LumenCloudApps), with a search box that filters by name or
  // app id. Kept in a dedicated container so a re-render doesn't touch the rest.
  function cloudRenderAppsSection(body, S, status) {
    var title = document.createElement("div");
    title.className = "lumen-sub-title";
    title.style.marginTop = "24px";
    title.textContent = S.appsTitle;
    body.appendChild(title);
    var hint = document.createElement("div");
    hint.className = "lumen-note";
    hint.textContent = S.gameSyncHint;
    body.appendChild(hint);

    var search = document.createElement("input");
    search.type = "text";
    search.className = "lumen-cloud-search";
    search.placeholder = S.appsSearch;
    body.appendChild(search);

    // Account filter — a small, discrete filter chip (person icon + compact
    // dropdown), shown ONLY when saves exist under 2+ Steam accounts. Sits
    // below the search. Populated after the fetch; defaults to the account with
    // the most save data.
    var acctRow = document.createElement("div");
    acctRow.className = "lumen-cloud-acct";
    acctRow.style.display = "none";
    var acctIco = document.createElement("span");
    acctIco.className = "fico";
    acctIco.innerHTML = '<svg viewBox="0 0 16 16" width="13" height="13">' +
      '<path fill="currentColor" d="M8 8a3 3 0 1 0 0-6 3 3 0 0 0 0 6zm0 1.5' +
      'c-2.9 0-5.2 1.5-5.2 3.3V14h10.4v-1.2c0-1.8-2.3-3.3-5.2-3.3z"/></svg>';
    var acctSel = document.createElement("select");
    acctSel.className = "lumen-cloud-acctsel";
    acctRow.appendChild(acctIco);
    acctRow.appendChild(acctSel);
    body.appendChild(acctRow);

    var list = document.createElement("div");
    list.textContent = S.appsLoading;
    body.appendChild(list);

    var allApps = [];          // local apps (per Steam account)
    var games = {};            // configurable games, including first-time saves
    var nameCache = {};
    var remoteResults = {};    // account id -> { set, stale } or { error }
    var remotePending = {};
    var shortcutMeta = {};     // account id -> { [cloudAppId]: { shortcut_name, shortcut_key, legacy, files, size, cn, valid } }
    var shortcutMetaPending = {};
    var artwork = {};
    var pendingArt = new WeakMap();
    var artObserver = typeof IntersectionObserver === "function" ? new IntersectionObserver(function (entries) {
      entries.forEach(function (entry) {
        if (!entry.isIntersecting || !pendingArt.has(entry.target)) return;
        artObserver.unobserve(entry.target);
        var load = pendingArt.get(entry.target);
        pendingArt.delete(entry.target);
        load();
      });
    }) : null;

    function loadShortcutArt(app, img) {
      function load() {
        var key = cloudGameKey(app);
        if (!artwork[key]) artwork[key] = call("LumenCloudShortcutArtwork", {
          json: JSON.stringify({ appid: app.appid, account: app.account }),
        }).then(function (raw) { return JSON.parse(raw).art; }).catch(function () { return null; });
        artwork[key].then(function (src) {
          if (typeof src === "string" && src.indexOf("data:image/") === 0) img.src = src;
        });
      }
      if (!artObserver) { load(); return; }
      pendingArt.set(img, load);
      artObserver.observe(img);
    }

    var currentAccount = null; // selected account id (null = show all)
    var provider = status && status.provider || "local";
    var remoteEnabled = provider !== "local" && status && status.authenticated === true;

    function draw() {
      if (artObserver) { artObserver.disconnect(); pendingArt = new WeakMap(); }
      // Wait for the selected account's initial result (including errors) so
      // the user doesn't see a local list jump to a merged list on success.
      if (!cloudAppsResolved(currentAccount, remoteResults)) {
        list.textContent = S.appsLoading;
        return;
      }
      var q = (search.value || "").trim().toLowerCase();
      var remote = currentAccount == null ? null : remoteResults[currentAccount];
      var remoteFailed = remote && remote.error != null;
      var remoteUnverified = remoteFailed || (remote && remote.stale);
      list.textContent = "";
      if (remoteUnverified) {
        var notice = document.createElement("div");
        notice.className = remoteFailed ? "lumen-err" : "lumen-note";
        notice.textContent = remoteFailed ? S.appsRemoteFail + remote.error : S.appsRemoteStale;
        list.appendChild(notice);
      }
      var combined = {};
      var consumedBackupKeys = {};
      cloudMergeApps(allApps, remote && remote.set, currentAccount).forEach(function (a) {
        if ((a.files || 0) > 0 || a.remote) combined[cloudGameKey(a)] = a;
      });
      Object.keys(games).forEach(function (key) {
        var game = games[key];
        if (game.shortcut && currentAccount != null && game.account !== currentAccount) return;
        if (!game.shortcut) {
          var backup = combined[key];
          combined[key] = Object.assign({ statsKnown: false }, backup, game);
          return;
        }
        var cloudId = game.cloud_id || game.appid;
        var cloudBackupKey = game.account + ":" + cloudId;
        var localBackupKey = game.account + ":" + game.appid;
        var matchedKey = null;
        var suggestedLegacy = false;
        if (combined[cloudBackupKey]) {
          matchedKey = cloudBackupKey;
        } else if (!game.cloud_id_pinned && cloudId !== game.appid && combined[localBackupKey]) {
          matchedKey = localBackupKey;
          suggestedLegacy = true;
        }
        var matchedBackup = matchedKey ? combined[matchedKey] : undefined;
        if (matchedKey) {
          consumedBackupKeys[matchedKey] = true;
          if (matchedKey !== localBackupKey) delete combined[matchedKey];
        }
        combined[localBackupKey] = Object.assign({ statsKnown: false }, matchedBackup, game, {
          appid: game.appid,
          cloud_id: suggestedLegacy ? game.appid : cloudId,
          legacy_suggested: suggestedLegacy,
        });
      });

      // Collect unmatched remote shortcut slots so another PC can link legacy or
      // differently-named cloud saves in 1 click without re-uploading.
      var acctMeta = currentAccount != null ? (shortcutMeta[currentAccount] || {}) : {};
      var unmatchedRemoteShortcuts = [];
      if (remote && remote.set && currentAccount != null) {
        Object.keys(remote.set).forEach(function (idStr) {
          var rid = Number(idStr);
          if (rid < 0x80000000 || rid > 0xfffffffe) return;
          var rkey = currentAccount + ":" + rid;
          if (consumedBackupKeys[rkey]) return;
          var m = acctMeta[rid];
          unmatchedRemoteShortcuts.push({
            appid: rid,
            shortcut_name: (m && m.shortcut_name) || "",
            shortcut_key: (m && m.shortcut_key) || "",
            legacy: !m || m.legacy !== false,
          });
          if (combined[rkey] && !combined[rkey].shortcut && m) {
            if (m.shortcut_name) combined[rkey].name = m.shortcut_name;
            if (m.valid && combined[rkey].statsKnown === false) {
              combined[rkey].files = m.files;
              combined[rkey].size = m.size;
              combined[rkey].statsKnown = true;
            }
          }
        });
      }
      unmatchedRemoteShortcuts.sort(function (a, b) {
        if (a.shortcut_name && !b.shortcut_name) return -1;
        if (!a.shortcut_name && b.shortcut_name) return 1;
        if (a.shortcut_name !== b.shortcut_name) return a.shortcut_name.localeCompare(b.shortcut_name);
        return a.appid - b.appid;
      });
      if (unmatchedRemoteShortcuts.length > 0 && currentAccount != null) {
        ensureShortcutMeta(currentAccount, unmatchedRemoteShortcuts.map(function (o) { return o.appid; }));
      }

      var shown = Object.values(combined).filter(function (a) {
        var n = (a.name || a.cloud_name || nameCache[a.appid] || "").toLowerCase();
        var cid = a.cloud_id ? String(a.cloud_id) : "";
        return !q || String(a.appid).indexOf(q) !== -1 || (cid && cid.indexOf(q) !== -1) || n.indexOf(q) !== -1;
      });
      shown.sort(function (a, b) { return a.appid - b.appid; });
      if (shown.length === 0) {
        var empty = document.createElement("div");
        empty.className = "lumen-empty";
        // An error or a stale list cannot establish that cloud saves are absent.
        empty.textContent = q ? "\u2014" : (remoteUnverified ? S.appsNoneLocal : S.appsNone);
        list.appendChild(empty);
        return;
      }
      shown.forEach(function (a) {
        list.appendChild(cloudAppCard(S, a, true, function (game) {
          var key = cloudGameKey(game);
          games[key] = Object.assign({}, games[key], game);
          if (game.shortcut) draw();
          else a.enabled = game.enabled;
        }, loadShortcutArt, a.shortcut ? unmatchedRemoteShortcuts : null));
      });
    }

    function ensureShortcutMeta(account, ids) {
      if (!remoteEnabled || account == null || !Array.isArray(ids) || ids.length === 0) return;
      if (!shortcutMeta[account]) shortcutMeta[account] = {};
      if (!shortcutMetaPending[account]) shortcutMetaPending[account] = {};
      var missing = ids.filter(function (id) {
        return !shortcutMeta[account][id] && !shortcutMetaPending[account][id];
      });
      if (missing.length === 0) return;
      missing.forEach(function (id) { shortcutMetaPending[account][id] = true; });
      call("LumenCloudShortcutMeta", {
        json: JSON.stringify({ account: account, appids: missing }),
      }).then(function (raw) {
        var r; try { r = JSON.parse(raw); } catch (e) {}
        var changed = false;
        if (r && r.success === true && Array.isArray(r.shortcuts)) {
          r.shortcuts.forEach(function (item) {
            var id = Number(item && item.app_id);
            if (!id) return;
            shortcutMeta[account][id] = item;
            changed = true;
          });
        }
        missing.forEach(function (id) {
          if (!shortcutMeta[account][id]) {
            shortcutMeta[account][id] = { app_id: id, valid: false, legacy: true, shortcut_name: "", shortcut_key: "" };
          }
        });
        if (changed) draw();
      }).catch(function () {
        // Mark failed IDs with an empty fallback so we don't spin in a redraw loop.
        missing.forEach(function (id) {
          if (!shortcutMeta[account][id]) {
            shortcutMeta[account][id] = { app_id: id, valid: false, legacy: true, shortcut_name: "", shortcut_key: "" };
          }
        });
      }).finally(function () {
        missing.forEach(function (id) { delete shortcutMetaPending[account][id]; });
      });
    }

    function ensureRemote(account, refresh) {
      if (account == null) { draw(); return Promise.resolve(); }
      if (!remoteEnabled) {
        var result = provider === "local" ? { set: {} } : { error: S.statusNotSignedIn };
        remoteResults[account] = result;
        draw();
        return Promise.resolve(result.set || null);
      }
      if (remotePending[account]) return remotePending[account];
      var previous = remoteResults[account];
      if (previous && previous.set && !refresh) { draw(); return Promise.resolve(previous.set); }
      var localAppids = allApps
        .filter(function (a) { return a.account === account; })
        .map(function (a) { return a.appid; });
      remotePending[account] = call("LumenCloudRemoteApps", {
        json: JSON.stringify({ account: account, local_appids: localAppids }),
      })
        .then(function (res) {
          var r; try { r = JSON.parse(res); } catch (e) {}
          if (!r || r.success !== true) throw new Error((r && r.error) || "remote list failed");
          var records = Array.isArray(r.apps) ? r.apps : r.appids;
          if (!Array.isArray(records)) throw new Error("invalid remote list");
          var set = cloudRemoteSet(records);
          remoteResults[account] = { set: set, stale: r.stale === true };
          if (typeof fetchAppName === "function") {
            Object.keys(set).forEach(function (rawId) {
              var id = Number(rawId);
              if (id < 0x80000000 && !games[id]) {
                fetchAppName(id).then(function (n) { if (n) nameCache[id] = n; }).catch(function () {});
              }
            });
          }
          draw();
          return set;
        })
        .catch(function (error) {
          remoteResults[account] = { error: error && error.message ? error.message : String(error) };
          draw();
          return null;
        })
        .then(function (set) { remotePending[account] = null; return set; });
      return remotePending[account];
    }

    search.addEventListener("input", draw);
    acctSel.addEventListener("change", function () {
      currentAccount = Number(acctSel.value);
      draw();
      ensureRemote(currentAccount, true);
    });

    return call("LumenCloudApps", {})
      .then(function (res) {
        var r; try { r = JSON.parse(res); } catch (e) {}
        if (!r || !r.success) throw new Error((r && r.error) || "load failed");
        allApps = r.apps || [];
        (r.games || []).forEach(function (game) { games[cloudGameKey(game)] = game; });
        var accounts = r.accounts || [];
        if (accounts.length >= 1) currentAccount = accounts[0].id; // default account
        if (accounts.length >= 2) {
          accounts.forEach(function (ac) {
            var o = document.createElement("option");
            o.value = String(ac.id);
            o.textContent = ac.name && ac.name.length ? ac.name : ("Account #" + ac.id);
            acctSel.appendChild(o);
          });
          acctSel.value = String(currentAccount);
          acctRow.style.display = "";
        }
        draw();
        if (typeof fetchAppName === "function") {
          allApps.forEach(function (a) {
            if (a.appid < 0x80000000 && !games[a.appid]) {
              fetchAppName(a.appid).then(function (n) { if (n) nameCache[a.appid] = n; }).catch(function () {});
            }
          });
        }
        return ensureRemote(currentAccount, true);
      })
      .catch(function (e) {
        list.textContent = "";
        var err = document.createElement("div");
        err.className = "lumen-err";
        err.textContent = S.appsLoadFail + (e && e.message ? e.message : e);
        list.appendChild(err);
      });
  }

  function cloudShowError(body, msg) {
    body.textContent = "";
    var err = document.createElement("div");
    err.className = "lumen-err";
    err.textContent = msg;
    body.appendChild(err);
  }

  // Open the OAuth page in the default browser so it comes to the FOREGROUND.
  // Route through Steam's own handler (__lumenOpenExternalUrl relay -> SteamClient
  // in SharedJSContext): Steam is the focused app, so it raises the browser. A
  // bare backend xdg-open from the sidecar can't (no focus-activation token under
  // Wayland). Fall back to the backend opener only if the relay can't run.
  function cloudOpenAuthUrl(url) {
    if (!url) return;
    call("__lumenOpenExternalUrl", { url: url })
      .then(function (res) {
        var ok = false;
        try { ok = JSON.parse(res).ok; } catch (e) {}
        if (!ok) call("LumenCloudOpenUrl", { json: JSON.stringify({ url: url }) }).catch(function () {});
      })
      .catch(function () {
        call("LumenCloudOpenUrl", { json: JSON.stringify({ url: url }) }).catch(function () {});
      });
  }

  // Kick off the OAuth flow: authorize, open the browser (focused), then poll
  // until done/timeout/error.
  function cloudStartSignIn(body, S, provider, statusEl, appliedStatus) {
    statusEl.textContent = S.signingIn;
    call("LumenCloudAuthorize", { json: JSON.stringify({ provider: provider }) })
      .then(function (res) {
        var r; try { r = JSON.parse(res); } catch (e) {}
        if (!r || r.status === "error") throw new Error((r && r.error) || "authorize failed");
        cloudOpenAuthUrl(r.auth_url);
        cloudPollAuth(body, S, provider, statusEl, appliedStatus);
      })
      .catch(function (e) { statusEl.textContent = S.signInFail + (e && e.message ? e.message : e); });
  }

  function cloudPollAuth(body, S, provider, statusEl, appliedStatus) {
    cloudStopAuthPoll();
    _cloudAuthTimer = setTimeout(function () {
      call("LumenCloudAuthPoll", {})
        .then(function (res) {
          var r; try { r = JSON.parse(res); } catch (e) {}
          if (!r) throw new Error("poll failed");
          if (r.status === "waiting") {
            cloudPollAuth(body, S, provider, statusEl, appliedStatus); return;
          }
          cloudStopAuthPoll();
          if (r.status === "done") {
            _cloudDraft.authenticated[provider] = true;
            _cloudDraft.sign_out_provider = null;
            cloudRender(body, S, appliedStatus);
          }
          else if (r.status === "timeout") { statusEl.textContent = S.signInTimeout; }
          else { statusEl.textContent = S.signInFail + (r.error || r.status); }
        })
        .catch(function (e) {
          cloudStopAuthPoll();
          statusEl.textContent = S.signInFail + (e && e.message ? e.message : e);
        });
    }, 1000);
  }

  // Fetch status and (re)draw. The public entry point the overlay calls.
  function cloudReload(body) {
    var S = cloudStrings();
    cloudStopAuthPoll();
    cloudStopImportPoll();
    return call("LumenCloudStatus", {})
      .then(function (res) {
        var status; try { status = JSON.parse(res); } catch (e) {}
        if (!status || !status.success) throw new Error((status && status.error) || "load failed");
        return cloudRender(body, S, status);
      })
      .catch(function (e) { cloudShowError(body, S.loadFail + (e && e.message ? e.message : e)); });
  }

  function renderCloud(body) {
    body.textContent = "Loading\u2026";
    return cloudReload(body);
  }
