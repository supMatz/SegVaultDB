// Prova dell'estensione: lib.js contro un segvault-server vero, ed extension.js con un finto modulo "vscode".
//   node editors/vscode/test.js [percorso di segvault-server]
"use strict";
const assert = require("assert");
const { spawn } = require("child_process");
const fs = require("fs");
const net = require("net");
const os = require("os");
const path = require("path");
const Module = require("module");

const server = path.resolve(process.argv[2] || path.join(__dirname, "../../segvault-server"));
let failed = 0, passed = 0;
async function check(name, fn) {
  try { await fn(); passed++; } catch (e) { failed++; console.log("FAIL", name, "\n ", e.stack || e); }
}

const freePort = () => new Promise((res) => { const s = net.createServer().listen(0, "127.0.0.1", () => { const p = s.address().port; s.close(() => res(p)); }); });

// ---- finto vscode: quanto basta a extension.js ----
const registered = {}, state = { html: null, diags: new Map(), errors: [], editor: null, secrets: new Map(), opened: [] };
const settings = {};
class EventEmitter { constructor() { this.l = []; this.event = (f) => this.l.push(f); } fire(x) { this.l.forEach((f) => f(x)); } }
class TreeItem { constructor(label, s) { this.label = label; this.collapsibleState = s; } }
class Range { constructor(a, b, c, d) { this.start = { line: a, character: b }; this.end = { line: c, character: d }; } }
const vscodeStub = {
  EventEmitter, TreeItem, Range,
  TreeItemCollapsibleState: { None: 0, Collapsed: 1 },
  ThemeIcon: class { constructor(id) { this.id = id; } },
  ViewColumn: { Beside: -2 },
  DiagnosticSeverity: { Error: 0 },
  Diagnostic: class { constructor(range, message) { this.range = range; this.message = message; } },
  languages: { createDiagnosticCollection: () => ({ set: (u, d) => state.diags.set(u, d), delete: (u) => state.diags.delete(u), dispose() {} }) },
  workspace: {
    getConfiguration: () => ({ get: (k) => settings[k] ?? ({ url: "", apiPrefix: "/api/v1", database: "" })[k] }),
    onDidChangeConfiguration: () => ({ dispose() {} }),
    openTextDocument: async (o) => { state.opened.push(o); return o; },
  },
  window: {
    get activeTextEditor() { return state.editor; },
    registerTreeDataProvider: (id, p) => { state.tree = p; return { dispose() {} }; },
    createWebviewPanel: () => ({ webview: { set html(h) { state.html = h; } }, onDidDispose() {}, reveal() {} }),
    showErrorMessage: (m) => state.errors.push(m),
    showTextDocument: async () => {},
    showInputBox: async () => state.input,
  },
  commands: { registerCommand: (id, fn) => { registered[id] = fn; return { dispose() {} }; } },
};
const load = Module._load;
Module._load = function (req, ...rest) { return req === "vscode" ? vscodeStub : load.call(this, req, ...rest); };

function editor(text, sel) {   // sel = [riga inizio, riga fine] oppure null (tutto il documento)
  const lines = text.split("\n");
  const doc = {
    uri: "untitled:1", lineCount: lines.length,
    getText: (r) => r ? lines.slice(r.start.line, r.end.line + 1).join("\n") : text,
    lineAt: (n) => ({ range: new Range(n, 0, n, lines[n].length) }),
  };
  const selection = sel ? { isEmpty: false, start: { line: sel[0] }, end: { line: sel[1] } } : { isEmpty: true };
  return { document: doc, selection };
}

(async () => {
  if (!fs.existsSync(server)) { console.log("segvault-server assente:", server); process.exit(1); }
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "segvault-vscode-"));
  const port = await freePort();
  const proc = spawn(server, ["-p", String(port), "--token", "tk-prova", dir], { stdio: "ignore" });
  const url = `http://127.0.0.1:${port}`;
  for (let i = 0; i < 100; i++) {
    try { if ((await fetch(url + "/health")).ok) break; } catch {}
    await new Promise((r) => setTimeout(r, 100));
  }
  const lib = require("./lib");
  const cfg = { url, token: "tk-prova" };

  try {
    await check("query e setup", async () => {
      const r = await lib.query(cfg,
        "CREATE DATABASE shop; CREATE TABLE shop.prodotto (id INT PRIMARY KEY, nome VARCHAR(40), note TEXT);" +
        "INSERT INTO shop.prodotto VALUES (1, '<b>&\"x\"</b>', NULL), (2, 'pera', 'ok');" +
        "CREATE TABLE shop.`strano nome` (a INT)");
      assert.strictEqual(r.length, 4);
      assert.strictEqual(r[2].rows_affected, 2);
    });
    await check("token sbagliato", async () => {
      await assert.rejects(lib.query({ url, token: "no" }, "SELECT 1"), lib.SegVaultError);
    });
    await check("server spento: messaggio chiaro", async () => {
      await assert.rejects(lib.query({ url: "http://127.0.0.1:1" }, "SELECT 1"), /non raggiungibile/);
    });
    await check("parametri", async () => {
      const [r] = await lib.query(cfg, "SELECT nome FROM shop.prodotto WHERE id = ?", [2]);
      assert.deepStrictEqual(r.rows, [["pera"]]);
    });
    await check("database dalle impostazioni", async () => {
      const [r] = await lib.query({ ...cfg, database: "shop" }, "SELECT COUNT(*) FROM prodotto");
      assert.deepStrictEqual(r.rows, [[2]]);
    });
    await check("explorer: database, tabelle, colonne", async () => {
      assert.ok((await lib.databases(cfg)).includes("shop"));
      assert.deepStrictEqual((await lib.tables(cfg, "shop")).map((t) => t.name), ["prodotto", "strano nome"]);
      assert.strictEqual(lib.ident("a`b"), "`a``b`");
      const cols = await lib.columns(cfg, "shop", "prodotto");
      assert.deepStrictEqual(cols.map((c) => [c.name, c.key]), [["id", "PRI"], ["nome", ""], ["note", ""]]);
      assert.strictEqual(cols[1].type, "varchar(40)");
    });
    await check("errore: statement e riga", async () => {
      const e = await lib.query(cfg, "SELECT 1;\nSELEC x").catch((x) => x);
      assert.ok(e instanceof lib.SegVaultError);
      assert.strictEqual(e.statement, 1); assert.strictEqual(e.line, 2);
      assert.strictEqual(e.results.length, 1);
    });
    await check("HTML: escape, NULL, numeri, righe modificate, errore", async () => {
      const r = await lib.query(cfg, "SELECT * FROM shop.prodotto ORDER BY id; UPDATE shop.prodotto SET note = 'x' WHERE id = 9");
      const h = lib.resultsHtml(r, new lib.SegVaultError("bad <x>", { line: 3 }), "SELECT '<script>'");
      assert.ok(h.includes("&lt;b&gt;&amp;&quot;x&quot;&lt;/b&gt;"));
      assert.ok(!h.includes("<script>"));
      assert.ok(h.includes('<td class="null">NULL</td>'));
      assert.ok(h.includes('<td class="num">1</td>'));
      assert.ok(h.includes("0 righe modificate"));
      assert.ok(h.includes("Errore (riga 3): bad &lt;x&gt;"));
      assert.ok(h.includes("default-src 'none'"));
    });
    await check("HTML: oltre 5000 righe", async () => {
      const rows = Array.from({ length: 6000 }, (_, i) => [i]);
      const h = lib.resultsHtml([{ columns: [{ name: "n", type: "INT" }], rows, row_count: 6000 }], null, "x");
      assert.ok(h.includes("mostrate le prime 5000"));
      assert.strictEqual(h.split("<tr>").length - 1, 5001);
    });

    // ---- extension.js ----
    const ext = require("./extension");
    const context = { subscriptions: [], secrets: { get: async (k) => state.secrets.get(k), store: async (k, v) => state.secrets.set(k, v), delete: async (k) => state.secrets.delete(k) } };
    settings.url = url;
    ext.activate(context);

    await check("ogni comando di package.json è registrato", async () => {
      const pkg = JSON.parse(fs.readFileSync(path.join(__dirname, "package.json"), "utf8"));
      const ids = pkg.contributes.commands.map((c) => c.command).sort();
      assert.deepStrictEqual(Object.keys(registered).sort(), ids);
      assert.strictEqual(pkg.main, "./extension.js");
      assert.strictEqual(pkg.contributes.views.explorer[0].id, "segvaultExplorer");
    });
    await check("albero senza token: avviso", async () => {
      const items = await state.tree.getChildren();
      assert.strictEqual(items.length, 1);
      assert.match(items[0].label, /non raggiungibile/);
    });
    await check("Set token, poi albero", async () => {
      state.input = "tk-prova";
      await registered["segvault.setToken"]();
      assert.strictEqual(state.secrets.get("segvault.token"), "tk-prova");
      const dbs = await state.tree.getChildren();
      const shop = dbs.find((d) => d.label === "shop");
      assert.strictEqual(shop.contextValue, "database");
      const tabs = await state.tree.getChildren(shop);
      assert.strictEqual(tabs[0].contextValue, "table");
      const cols = await state.tree.getChildren(tabs[0]);
      assert.strictEqual(cols[0].description, "int · PK");
      assert.strictEqual(cols[0].iconPath.id, "key");
    });
    await check("Select top 100 con un nome con lo spazio", async () => {
      await registered["segvault.selectTop"]({ db: "shop", table: "strano nome" });
      assert.ok(state.html.includes("0 righe"), state.html.slice(-300));
    });
    await check("Run query: tutto il documento", async () => {
      state.editor = editor("USE shop;\nSELECT nome FROM prodotto WHERE id = 2;");
      await registered["segvault.runQuery"]();
      assert.ok(state.html.includes("<td>pera</td>"));
      assert.strictEqual(state.diags.size, 0);
    });
    await check("Run query: errore sulla riga giusta della selezione", async () => {
      state.errors.length = 0;
      state.editor = editor("-- a\n-- b\nSELECT 1;\nSELECT 2;\nSELEC 3;", [2, 4]);
      await registered["segvault.runQuery"]();
      const d = state.diags.get("untitled:1");
      assert.ok(d && d[0].range.start.line === 4, JSON.stringify(d));
      assert.strictEqual(state.errors.length, 1);
      assert.ok(state.html.includes("Statement 2"));   // i risultati prima dell'errore restano
    });
    await check("Run query: l'errore sparisce alla prova successiva", async () => {
      state.editor = editor("SELECT 1");
      await registered["segvault.runQuery"]();
      assert.strictEqual(state.diags.size, 0);
    });
    await check("New query da un database", async () => {
      await registered["segvault.newQuery"]({ db: "sh`op" });
      assert.deepStrictEqual(state.opened.pop(), { language: "sql", content: "USE `sh``op`;\n\n" });
    });
  } finally {
    proc.kill();
    fs.rmSync(dir, { recursive: true, force: true });
  }
  console.log(`vscode: ${passed} passate, ${failed} fallite`);
  process.exit(failed ? 1 : 0);
})();
