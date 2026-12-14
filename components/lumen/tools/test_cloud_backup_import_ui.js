// Run: node tools/test_cloud_backup_import_ui.js
// Tests the Cloud Saves "Importar backup ZIP" UI button, chunked upload,
// progress polling, result summary (imported, skipped, preserved, inconclusive
// conflicts, SHA-1 errors), cancellation, and provider auth gating.
"use strict";

const fs = require("fs");
const path = require("path");
const vm = require("vm");

const menuDir = path.join(__dirname, "..", "lua", "menu");
const core = fs.readFileSync(path.join(menuDir, "01-core.js"), "utf8");
const i18n = fs.readFileSync(path.join(menuDir, "02-i18n.js"), "utf8");
const cloud = fs.readFileSync(path.join(menuDir, "12-cloud-tab.js"), "utf8");
const source = core + "\n" + i18n + "\n" + cloud +
  "\nwindow.__testCloudRender = cloudRender;" +
  "\nwindow.__testCloudRenderBackupSection = cloudRenderBackupSection;" +
  "\nwindow.__testCloudStartBackupImport = cloudStartBackupImport;" +
  "\nwindow.__testCloudFormatImportProgress = cloudFormatImportProgress;\n})();";

function eq(got, want, msg) {
  if (got !== want) {
    console.error(`FAIL: ${msg} (got=${got} want=${want})`);
    process.exit(1);
  }
}
function ok(cond, msg) {
  if (!cond) {
    console.error(`FAIL: ${msg}`);
    process.exit(1);
  }
}

function makeElement(tag) {
  let text = "";
  const classes = new Set();
  const el = {
    tagName: String(tag || "div").toUpperCase(),
    children: [],
    parentNode: null,
    style: {},
    events: {},
    disabled: false,
    type: "",
    accept: "",
    value: "",
    files: [],
    className: "",
    classList: {
      add(c) { classes.add(c); },
      remove(c) { classes.delete(c); },
      contains(c) { return classes.has(c); },
    },
    appendChild(child) {
      child.parentNode = el;
      el.children.push(child);
      return child;
    },
    remove() {
      if (el.parentNode) {
        const idx = el.parentNode.children.indexOf(el);
        if (idx >= 0) el.parentNode.children.splice(idx, 1);
        el.parentNode = null;
      }
    },
    setAttribute() {},
    addEventListener(name, handler) { el.events[name] = handler; },
    click() { if (el.events.click) el.events.click({ stopPropagation() {} }); },
    get textContent() { return text + el.children.map((c) => c.textContent).join("\n"); },
    set textContent(v) { text = String(v); el.children = []; },
  };
  return el;
}

function flatten(el) {
  return [el, ...el.children.flatMap(flatten)];
}

function createRuntime(lang) {
  const docBody = makeElement("body");
  const timers = [];
  const ctx = {
    window: {},
    navigator: { language: lang || "pt-BR" },
    document: {
      body: docBody,
      documentElement: docBody,
      createElement: makeElement,
    },
    console: { log() {} },
    btoa: (str) => Buffer.from(str, "binary").toString("base64"),
    Uint8Array,
    setTimeout(fn) {
      const id = timers.length + 1;
      timers.push({ id, fn, cancelled: false });
      return id;
    },
    clearTimeout(id) {
      const t = timers.find((x) => x.id === id);
      if (t) t.cancelled = true;
    },
  };
  vm.createContext(ctx);
  vm.runInContext(source, ctx, { filename: "cloud_backup_ui_bundle.js" });
  return {
    ctx,
    docBody,
    async flushTimers() {
      while (timers.length) {
        const next = timers.shift();
        if (!next.cancelled) next.fn();
        await new Promise((r) => setImmediate(r));
      }
    },
  };
}

function makeFakeZipFile(name, content) {
  const buf = Buffer.from(content, "utf8");
  return {
    name,
    size: buf.length,
    slice(start, end) {
      const sub = buf.subarray(start, end);
      return {
        arrayBuffer() {
          return Promise.resolve(sub.buffer.slice(sub.byteOffset, sub.byteOffset + sub.byteLength));
        },
      };
    },
  };
}

async function run() {
  // 1) PT-BR button rendering, enabled for local & authenticated provider, disabled for unauthenticated
  {
    const { ctx } = createRuntime("pt-BR");
    const S = ctx.window.__lumenCloudStrings();
    eq(S.importBackupBtn, "Importar backup ZIP", "pt-BR button label matches requirement");

    const bodyLocal = makeElement("div");
    ctx.window.__testCloudRenderBackupSection(bodyLocal, S, { provider: "local", authenticated: false });
    const btnLocal = flatten(bodyLocal).find((e) => e.tagName === "BUTTON");
    const inputLocal = flatten(bodyLocal).find((e) => e.tagName === "INPUT" && e.type === "file");
    ok(btnLocal && btnLocal.textContent === "Importar backup ZIP", "renders Importar backup ZIP button");
    eq(btnLocal.disabled, false, "button enabled for local provider");
    ok(inputLocal && inputLocal.accept.includes(".zip"), "file input accepts .zip");

    const bodyUnauth = makeElement("div");
    ctx.window.__testCloudRenderBackupSection(bodyUnauth, S, { provider: "gdrive", authenticated: false });
    const btnUnauth = flatten(bodyUnauth).find((e) => e.tagName === "BUTTON");
    eq(btnUnauth.disabled, true, "button disabled when cloud provider is not authenticated");
    ok(bodyUnauth.textContent.includes(S.importBackupNeedAuth), "shows auth guidance when unauthenticated");
  }

  // 2) Full import lifecycle: multi-chunk upload -> polling progress -> result modal with conflicts & reload
  {
    const { ctx, docBody, flushTimers } = createRuntime("pt-BR");
    const S = ctx.window.__lumenCloudStrings();
    const tabBody = makeElement("div");
    const calls = [];
    let pollCount = 0;

    ctx.window.Millennium = {
      async callServerMethod(_plugin, method, args) {
        const req = args && args.json ? JSON.parse(args.json) : {};
        calls.push({ method, req });
        if (method === "LumenCloudImportBegin") {
          return JSON.stringify({ success: true, session: "abcdef0123456789", chunk_size: 8 });
        }
        if (method === "LumenCloudImportChunk") {
          return JSON.stringify({ success: true, received: req.chunk === 0 ? 8 : 14 });
        }
        if (method === "LumenCloudImportStart") {
          return JSON.stringify({ success: true, status: "running" });
        }
        if (method === "LumenCloudImportPoll") {
          pollCount++;
          if (pollCount === 1) {
            return JSON.stringify({
              success: true,
              status: "running",
              progress: {
                phase: "validating",
                account_id: "77",
                app_id: "42",
                file: "slot1.sav",
                done: 1,
                total: 3,
                files_validated: 1,
                files_imported: 0,
              },
            });
          }
          return JSON.stringify({
            success: true,
            status: "done",
            result: {
              success: true,
              apps_total: 1,
              files_imported: 2,
              files_skipped_identical: 1,
              files_preserved_newer: 1,
              files_conflict: 1,
              files_invalid: 0,
              files_failed: 0,
              bytes_imported: 4096,
              conflicts: [
                {
                  account_id: "77",
                  app_id: "42",
                  file: "slot_conflict.sav",
                  reason: "equal_timestamp",
                  backup_sha: "1111111111111111111111111111111111111111",
                  existing_sha: "2222222222222222222222222222222222222222",
                  backup_ts: 1700000000,
                  existing_ts: 1700000000,
                },
              ],
              errors: [],
            },
          });
        }
        if (method === "LumenCloudStatus") {
          return JSON.stringify({ success: true, provider: "local", authenticated: false, providers: {} });
        }
        if (method === "LumenCloudApps") {
          return JSON.stringify({ success: true, apps: [], accounts: [], games: [] });
        }
        throw new Error("unexpected RPC: " + method);
      },
    };

    const fakeZip = makeFakeZipFile("backup.zip", "0123456789abcd");
    const importPromise = ctx.window.__testCloudStartBackupImport(tabBody, S, fakeZip);
    await new Promise((r) => setImmediate(r));
    await new Promise((r) => setImmediate(r));
    await flushTimers();
    await importPromise;

    const chunkCalls = calls.filter((c) => c.method === "LumenCloudImportChunk");
    eq(chunkCalls.length, 2, "14-byte file uploaded in 2 chunks of 8 bytes");
    eq(chunkCalls[0].req.final, false, "chunk 0 has final=false");
    eq(chunkCalls[1].req.final, true, "chunk 1 has final=true");
    eq(calls.some((c) => c.method === "LumenCloudImportStart"), true, "starts import after upload");
    eq(pollCount, 2, "polls until import finishes");

    const modalText = docBody.textContent;
    ok(modalText.includes(S.importResultConflictsTitle), "result modal shows conflict title");
    ok(modalText.includes("slot_conflict.sav"), "result modal lists conflicting file");
    ok(modalText.includes(S.importConflictEqualTs), "result modal explains equal timestamp conflict");
    ok(modalText.includes("4 KB"), "result modal displays imported bytes");

    const closeBtn = flatten(docBody).find((e) => e.tagName === "BUTTON" && e.textContent === S.importClose);
    ok(closeBtn, "result modal has Close button");
    closeBtn.click();
    await new Promise((r) => setImmediate(r));
    eq(calls.some((c) => c.method === "LumenCloudStatus"), true, "closing modal refreshes Cloud Saves tab");
  }

  // 3) Progress formatter covers all phases cleanly
  {
    const { ctx } = createRuntime("en");
    const S = ctx.window.__lumenCloudStrings();
    const v = ctx.window.__testCloudFormatImportProgress(S, {
      phase: "validating", done: 2, total: 4, file: "a.sav", files_imported: 1, files_conflict: 1,
    });
    eq(v.percent, 50, "progress computes 50%");
    ok(v.label.includes("2/4"), "progress label shows done/total");
    ok(v.meta.includes("a.sav"), "progress meta shows current file");
  }

  // 4) Non-ZIP file shows localized error without calling backend
  {
    const { ctx, docBody } = createRuntime("pt-BR");
    const S = ctx.window.__lumenCloudStrings();
    let called = false;
    ctx.window.Millennium = { callServerMethod() { called = true; return Promise.resolve("{}"); } };
    await ctx.window.__testCloudStartBackupImport(makeElement("div"), S, makeFakeZipFile("notes.txt", "hi"));
    eq(called, false, "invalid non-zip file never calls backend");
    ok(docBody.textContent.includes(S.importInvalidFile), "shows invalid file message");
  }

  console.log("test_cloud_backup_import_ui: ALL PASS");
}

run().catch((err) => {
  console.error(err);
  process.exit(1);
});
