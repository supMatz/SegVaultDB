// Prova del binding Node: make test-embed
'use strict';
const fs = require('fs');
const os = require('os');
const path = require('path');
const { execFileSync } = require('child_process');
const sv = require('./index.js');

let ok = 0, fail = 0;
const check = (c, what) => { if (c) ok++; else { fail++; console.log('FAIL:', what); } };
const throws = (f) => { try { f(); return null; } catch (e) { return e; } };

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'svdb-node-'));
const db = sv.connect(dir);
check(sv.connect(dir) === db, 'seconda connect');
check(/^\d+\.\d+\.\d+$/.test(sv.version()), 'versione');
db.run('CREATE DATABASE app; USE app');
db.execute('CREATE TABLE t (id INT AUTO_INCREMENT PRIMARY KEY, nome VARCHAR(20), n BIGINT)');
let r = db.execute('INSERT INTO t (nome, n) VALUES (?, ?)', ['anna', '9007199254740993']);
check(r.rowsAffected === 1 && r.lastInsertId === 1, 'insert');
db.execute('INSERT INTO t (nome, n) VALUES (:nome, :n)', { nome: 'è "q"', n: -5 });
r = db.execute('SELECT id, nome, n FROM t ORDER BY id');
check(r.rows[0][2] === '9007199254740993', 'intero oltre 2^53 come stringa: ' + JSON.stringify(r.rows[0]));
check(r.objects()[1].nome === 'è "q"' && r.objects()[1].n === -5, 'objects/utf-8');
let e = throws(() => db.run('SELECT 1;\nSELECT * FROM nessuna'));
check(e instanceof sv.SegVaultError && e.statement === 1 && e.line === 2, 'errore: ' + (e && e.message));
check(throws(() => db.execute(42)) instanceof TypeError, 'sql non stringa');
check(db.execute('/* niente */') === null, 'nessuno statement');
db.execute('BEGIN');
for (let i = 0; i < 2000; i++) db.execute('INSERT INTO t (nome, n) VALUES (?, ?)', ['r' + i, i]);
db.execute('COMMIT');
check(JSON.stringify(db.execute("SELECT COUNT(*), SUM(n) FROM t WHERE nome LIKE 'r%'").rows[0]) === '[2000,1999000]', '2000 righe');
db.close();
check(throws(() => db.execute('SELECT 1')) instanceof sv.SegVaultError, 'dopo close');
const n = execFileSync(process.execPath, ['-e',
  `const sv=require(${JSON.stringify(path.join(__dirname, 'index.js'))});console.log(sv.connect(${JSON.stringify(dir)}).execute('SELECT COUNT(*) FROM app.t').rows[0][0])`],
  { timeout: 120000 }).toString().trim();
check(n === '2002', 'dati persistiti: ' + n);
console.log(`node embed: ${ok}/${ok + fail}`);
process.exit(fail ? 1 : 0);
