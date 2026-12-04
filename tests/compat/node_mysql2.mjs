// P3.13: Node + mysql2 contro il protocollo MySQL di SegVault (connessione, prepared statement col protocollo binario,
// pool, transazioni, errori). Uso: node node_mysql2.mjs PORTA   (mysql2 installato nella cartella)
import mysql from 'mysql2/promise';

const port = Number(process.argv[2] || 3306);
let checks = 0, failed = 0;
function check(ok, what, extra = '') {
  checks++;
  if (!ok) { failed++; console.log(`FAIL mysql2: ${what} ${extra}`); }
}

const cfg = { host: '127.0.0.1', port, user: 'root', password: process.env.SV_PASSWORD || '', supportBigNumbers: true, bigNumberStrings: true };
const c = await mysql.createConnection(cfg);
await c.query('DROP DATABASE IF EXISTS compat_node');
await c.query('CREATE DATABASE compat_node');
await c.query('USE compat_node');
await c.query(`CREATE TABLE t (id INT AUTO_INCREMENT PRIMARY KEY, name VARCHAR(50) UNIQUE, price DECIMAL(10,2),
               created DATETIME, data BLOB, flag TINYINT(1), n BIGINT)`);
// prepared statement (COM_STMT_PREPARE / EXECUTE: protocollo binario), con NULL, Unicode, byte, BIGINT oltre 2^53
const bin = Buffer.from([0, 1, 2, 255, 254, 0]);
const [r1] = await c.execute('INSERT INTO t (name, price, created, data, flag, n) VALUES (?, ?, ?, ?, ?, ?)',
  ['caffè ☕', '12.50', '2026-12-04 10:20:30', bin, 1, '9007199254740993']);
check(r1.insertId === 1 && r1.affectedRows === 1, 'insertId / affectedRows', JSON.stringify(r1));
const [r2] = await c.execute('INSERT INTO t (name, price, created, data, flag, n) VALUES (?, ?, ?, ?, ?, ?)', ['nullo', null, null, null, null, null]);
check(r2.insertId === 2, 'second insertId', JSON.stringify(r2));
const [rows] = await c.execute('SELECT * FROM t WHERE id = ?', [1]);
const row = rows[0] || {};
check(row.name === 'caffè ☕', 'Unicode text', JSON.stringify(row.name));
check(row.price === '12.50', 'DECIMAL as exact string', JSON.stringify(row.price));
check(row.created instanceof Date && row.created.getFullYear() === 2026 && row.created.getSeconds() === 30, 'DATETIME', String(row.created));
check(Buffer.isBuffer(row.data) && row.data.equals(bin), 'BLOB bytes', row.data && row.data.toString('hex'));
check(row.flag === 1, 'TINYINT(1)', JSON.stringify(row.flag));
check(String(row.n) === '9007199254740993', 'BIGINT beyond 2^53', JSON.stringify(row.n));
const [nul] = await c.execute('SELECT price, created, data, n FROM t WHERE id = ?', [2]);
check(nul[0] && nul[0].price === null && nul[0].created === null && nul[0].data === null && nul[0].n === null, 'NULLs', JSON.stringify(nul[0]));
// testo (COM_QUERY) con lo stesso risultato
const [tq] = await c.query('SELECT name, price FROM t ORDER BY id');
check(tq.length === 2 && tq[0].name === 'caffè ☕' && tq[0].price === '12.50', 'text protocol', JSON.stringify(tq));
// errore di chiave duplicata: codice e stato SQL di MySQL
try { await c.execute('INSERT INTO t (name) VALUES (?)', ['nullo']); check(false, 'duplicate key must fail'); }
catch (e) { check(e.errno === 1062 && e.sqlState === '23000', 'duplicate key error 1062 / 23000', `${e.errno} ${e.sqlState} ${e.message}`); }
// transazioni
await c.beginTransaction();
await c.execute('INSERT INTO t (name) VALUES (?)', ['annullata']);
await c.rollback();
const [cnt1] = await c.query('SELECT COUNT(*) AS k FROM t');
check(Number(cnt1[0].k) === 2, 'ROLLBACK', JSON.stringify(cnt1));
await c.beginTransaction();
await c.execute('INSERT INTO t (name) VALUES (?)', ['confermata']);
await c.commit();
const [cnt2] = await c.query('SELECT COUNT(*) AS k FROM t');
check(Number(cnt2[0].k) === 3, 'COMMIT', JSON.stringify(cnt2));
// statement preparato riusato molte volte
for (let i = 0; i < 50; i++) await c.execute('INSERT INTO t (name, n) VALUES (?, ?)', [`r${i}`, i]);
const [sum] = await c.execute('SELECT SUM(n) AS s FROM t WHERE name LIKE ?', ['r%']);
check(String(sum[0].s) === '1225', 'reused prepared statement', JSON.stringify(sum));
// pool: query concorrenti su più connessioni
const pool = mysql.createPool({ ...cfg, database: 'compat_node', connectionLimit: 5 });
const res = await Promise.all(Array.from({ length: 20 }, (_, i) => pool.execute('SELECT ? + 1 AS v, COUNT(*) AS k FROM t', [i])));
check(res.every(([r], i) => Number(r[0].v) === i + 1 && Number(r[0].k) === 53), 'pool, 20 concurrent queries');
await pool.end();
await c.query('DROP DATABASE compat_node');
await c.end();
console.log(failed ? `mysql2: ${failed} of ${checks} checks FAILED` : `OK mysql2: ${checks} checks`);
process.exit(failed ? 1 : 0);
