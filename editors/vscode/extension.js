// Estensione VS Code per SegVault: explorer (database, tabelle, colonne) ed esecuzione delle query
// tramite l'API HTTP di segvault-server. Il token sta nel SecretStorage di VS Code, non nelle impostazioni.
"use strict";
const vscode = require("vscode");
const lib = require("./lib");

let secrets;

async function config() {
  const c = vscode.workspace.getConfiguration("segvault");
  return {
    url: c.get("url"),
    prefix: c.get("apiPrefix"),
    database: c.get("database") || undefined,
    token: (await secrets.get("segvault.token")) || undefined,
  };
}

class Explorer {
  constructor() {
    this._changed = new vscode.EventEmitter();
    this.onDidChangeTreeData = this._changed.event;
  }
  refresh() { this._changed.fire(); }

  getTreeItem(node) { return node; }

  async getChildren(node) {
    const cfg = await config();
    try {
      if (!node) {
        return (await lib.databases(cfg)).map((db) => {
          const it = new vscode.TreeItem(db, vscode.TreeItemCollapsibleState.Collapsed);
          it.contextValue = "database"; it.db = db;
          it.iconPath = new vscode.ThemeIcon("database");
          return it;
        });
      }
      if (node.contextValue === "database") {
        return (await lib.tables(cfg, node.db)).map((t) => {
          const it = new vscode.TreeItem(t.name, vscode.TreeItemCollapsibleState.Collapsed);
          it.contextValue = "table"; it.db = node.db; it.table = t.name;
          it.iconPath = new vscode.ThemeIcon(t.view ? "eye" : "table");
          return it;
        });
      }
      if (node.contextValue === "table") {
        return (await lib.columns(cfg, node.db, node.table)).map((c) => {
          const it = new vscode.TreeItem(c.name, vscode.TreeItemCollapsibleState.None);
          it.description = c.type + (c.key === "PRI" ? " · PK" : c.key ? " · " + c.key : "");
          it.iconPath = new vscode.ThemeIcon(c.key === "PRI" ? "key" : "symbol-field");
          return it;
        });
      }
    } catch (e) {
      if (!node) {
        const it = new vscode.TreeItem("SegVault non raggiungibile: " + e.message);
        it.tooltip = "Impostazioni segvault.url / segvault.apiPrefix, comando “SegVault: Set token”";
        it.iconPath = new vscode.ThemeIcon("warning");
        return [it];
      }
      vscode.window.showErrorMessage("SegVault: " + e.message);
    }
    return [];
  }
}

let panel;
const diagnostics = vscode.languages.createDiagnosticCollection("segvault");

function show(html) {
  if (!panel) {
    panel = vscode.window.createWebviewPanel("segvaultResults", "SegVault: risultati",
      { viewColumn: vscode.ViewColumn.Beside, preserveFocus: true }, { enableScripts: false });
    panel.onDidDispose(() => { panel = undefined; });
  }
  panel.webview.html = html;
  panel.reveal(undefined, true);
}

async function runSql(sql, doc, firstLine) {
  if (doc) diagnostics.delete(doc.uri);
  let results = [], error = null;
  try {
    results = await lib.query(await config(), sql);
  } catch (e) {
    error = e; results = e.results || [];
    if (doc && e.line) {
      const line = Math.min(firstLine + e.line - 1, doc.lineCount - 1);
      diagnostics.set(doc.uri, [new vscode.Diagnostic(doc.lineAt(line).range, e.message, vscode.DiagnosticSeverity.Error)]);
    }
    vscode.window.showErrorMessage("SegVault: " + e.message);
  }
  show(lib.resultsHtml(results, error, sql));
}

function activate(context) {
  secrets = context.secrets;
  const explorer = new Explorer();
  const reg = (id, fn) => context.subscriptions.push(vscode.commands.registerCommand(id, fn));

  context.subscriptions.push(vscode.window.registerTreeDataProvider("segvaultExplorer", explorer), diagnostics);

  reg("segvault.refresh", () => explorer.refresh());

  reg("segvault.runQuery", async () => {
    const ed = vscode.window.activeTextEditor;
    if (!ed) return;
    const sel = ed.selection;
    const sql = sel.isEmpty ? ed.document.getText() : ed.document.getText(sel);
    if (!sql.trim()) return;
    await runSql(sql, ed.document, sel.isEmpty ? 0 : sel.start.line);
    explorer.refresh();   // CREATE / DROP cambiano l'albero
  });

  reg("segvault.selectTop", (node) => {
    if (node?.table) return runSql(`SELECT * FROM ${lib.ident(node.db)}.${lib.ident(node.table)} LIMIT 100`);
  });

  reg("segvault.newQuery", async (node) => {
    const content = node?.db ? `USE ${lib.ident(node.db)};\n\n` : "";
    const doc = await vscode.workspace.openTextDocument({ language: "sql", content });
    await vscode.window.showTextDocument(doc);
  });

  reg("segvault.setToken", async () => {
    const t = await vscode.window.showInputBox({ prompt: "Token di segvault-server (vuoto = nessun token)", password: true, ignoreFocusOut: true });
    if (t === undefined) return;
    if (t) await secrets.store("segvault.token", t); else await secrets.delete("segvault.token");
    explorer.refresh();
  });

  context.subscriptions.push(vscode.workspace.onDidChangeConfiguration((e) => {
    if (e.affectsConfiguration("segvault")) explorer.refresh();
  }));
}

function deactivate() {}

module.exports = { activate, deactivate };
