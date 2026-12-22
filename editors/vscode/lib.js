// Parte dell'estensione che non dipende da VS Code: chiamate HTTP, query dell'explorer, tabella HTML.
// La prova test.js la usa contro un segvault-server vero.
"use strict";

class SegVaultError extends Error {
  constructor(message, e = {}) {
    super(message);
    this.statement = e.statement;   // indice dello statement fallito (0 = il primo)
    this.line = e.line;             // riga nel testo SQL (da 1)
    this.results = e.results || [];
  }
}

/** POST /query. cfg = { url, token, database, prefix }. Ritorna l'array dei risultati. */
async function query(cfg, sql, params = []) {
  const url = (cfg.url || "http://127.0.0.1:8484").replace(/\/+$/, "") + (cfg.prefix || "/api/v1") + "/query";
  const headers = { "Content-Type": "application/json" };
  if (cfg.token) headers.Authorization = "Bearer " + cfg.token;
  const body = { sql, params };
  if (cfg.database) body.database = cfg.database;
  let res;
  try {
    res = await fetch(url, { method: "POST", headers, body: JSON.stringify(body) });
  } catch (err) {
    throw new SegVaultError(`server non raggiungibile su ${url} (${err.cause?.code || err.message})`);
  }
  let data;
  try { data = await res.json(); } catch { data = { ok: false, error: { message: `HTTP ${res.status}` } }; }
  if (!data.ok) {
    const e = data.error || {};
    throw new SegVaultError(e.message || `HTTP ${res.status}`, { ...e, results: data.results });
  }
  return data.results;
}

const col = (rows, i = 0) => rows.map((r) => r[i]);

async function databases(cfg) {
  const [r] = await query(cfg, "SELECT SCHEMA_NAME FROM information_schema.SCHEMATA ORDER BY 1");
  return col(r.rows);
}

/** [{ name, view }] */
async function tables(cfg, db) {
  const [r] = await query(cfg,
    "SELECT TABLE_NAME, TABLE_TYPE FROM information_schema.TABLES WHERE TABLE_SCHEMA = ? ORDER BY 1", [db]);
  return r.rows.map(([name, type]) => ({ name, view: type === "VIEW" }));
}

/** [{ name, type, key }] */
async function columns(cfg, db, table) {
  const [r] = await query(cfg,
    "SELECT COLUMN_NAME, COLUMN_TYPE, COLUMN_KEY FROM information_schema.COLUMNS " +
    "WHERE TABLE_SCHEMA = ? AND TABLE_NAME = ? ORDER BY ORDINAL_POSITION", [db, table]);
  return r.rows.map(([name, type, key]) => ({ name, type, key }));
}

const MAX_ROWS = 5000;

const ident = (s) => "`" + String(s).replace(/`/g, "``") + "`";

const esc = (s) => String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]);

function cell(v) {
  if (v === null) return '<td class="null">NULL</td>';
  if (typeof v === "object") v = JSON.stringify(v);
  return `<td${typeof v === "number" ? ' class="num"' : ""}>${esc(v)}</td>`;
}

/** Pagina HTML con una tabella per statement; error = SegVaultError o null. */
function resultsHtml(results, error, sql) {
  const parts = results.map((r, i) => {
    const head = `<h3>Statement ${i + 1}${r.time_ms !== undefined ? ` <small>${r.time_ms} ms</small>` : ""}</h3>`;
    if (!r.columns) {
      const id = r.last_insert_id ? `, last_insert_id ${esc(r.last_insert_id)}` : "";
      return `${head}<p>${esc(r.rows_affected ?? 0)} righe modificate${id}</p>`;
    }
    const th = r.columns.map((c) => `<th title="${esc(c.type)}">${esc(c.name)}</th>`).join("");
    const shown = r.rows.slice(0, MAX_ROWS);   // shortcut: oltre MAX_ROWS righe non si vedono, aggiungere le pagine se serve
    const tr = shown.map((row) => `<tr>${row.map(cell).join("")}</tr>`).join("");
    const more = r.rows.length > MAX_ROWS ? ` (mostrate le prime ${MAX_ROWS})` : "";
    return `${head}<p>${esc(r.row_count ?? r.rows.length)} righe${more}</p><table><thead><tr>${th}</tr></thead><tbody>${tr}</tbody></table>`;
  });
  if (error) {
    const where = error.line ? ` (riga ${esc(error.line)})` : "";
    parts.push(`<p class="err">Errore${where}: ${esc(error.message)}</p>`);
  }
  return `<!DOCTYPE html><html><head><meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline'">
<style>
body { font-family: var(--vscode-font-family); color: var(--vscode-foreground); }
table { border-collapse: collapse; font-family: var(--vscode-editor-font-family); font-size: var(--vscode-editor-font-size); }
th, td { border: 1px solid var(--vscode-panel-border, #8884); padding: 2px 8px; text-align: left; white-space: pre; }
th { position: sticky; top: 0; background: var(--vscode-editor-background); }
td.num { text-align: right; } td.null { opacity: .5; font-style: italic; }
.err { color: var(--vscode-errorForeground); } small { opacity: .6; font-weight: normal; }
pre { opacity: .7; }
</style></head><body><pre>${esc(sql.length > 2000 ? sql.slice(0, 2000) + "…" : sql)}</pre>${parts.join("\n")}</body></html>`;
}

module.exports = { SegVaultError, query, databases, tables, columns, ident, resultsHtml };
