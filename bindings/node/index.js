// SegVault in-process per Node (EC1): il motore dentro il processo, senza server, come better-sqlite3.
//   const sv = require('./bindings/node');
//   const db = sv.connect('/percorso/dati');
//   db.execute('INSERT INTO t VALUES (?, ?)', [1, 'anna']);
//   db.execute('SELECT * FROM t').rows;   // [[1, 'anna']]
// Chiamate sincrone. Interi oltre 2^53 arrivano come stringhe, per non perdere cifre.
'use strict';
const addon = require('./segvault.node');

class SegVaultError extends Error {
  constructor(e) {
    super(e.message);
    this.name = 'SegVaultError';
    this.statement = e.statement;
    this.line = e.line;
    this.column = e.column;
  }
}

function page(p) {
  const columns = (p.columns || []).map((c) => c.name);
  return {
    columns,
    types: (p.columns || []).map((c) => c.type),
    rows: p.rows || [],
    rowsAffected: p.rows_affected || 0,
    lastInsertId: p.last_insert_id || 0,
    objects() { return this.rows.map((r) => Object.fromEntries(columns.map((c, i) => [c, r[i]]))); },
  };
}

class Connection {
  constructor(dir) { addon.open(dir); this.open = true; }
  run(sql, params) {
    if (!this.open) throw new SegVaultError({ message: 'connection closed' });
    const out = JSON.parse(addon.query(sql, params === undefined || params === null ? null : JSON.stringify(params)));
    if (!out.ok) throw new SegVaultError(out.error);
    return out.results.map(page);
  }
  execute(sql, params) { const r = this.run(sql, params); return r.length ? r[r.length - 1] : null; }
  close() { if (this.open) { addon.close(); this.open = false; } }
}

let conn = null;
// shortcut: il motore è un singleton di processo; una seconda connect riusa la prima finché non si chiude
function connect(dir) { if (!conn || !conn.open) conn = new Connection(dir); return conn; }

module.exports = { connect, SegVaultError, version: addon.version };
