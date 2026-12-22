"""Prova del binding Python: make test-embed (SEGVAULT_LIB punta alla .so costruita)."""
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import segvault_local as sv  # noqa: E402

ok = fail = 0


def check(cond, what):
    global ok, fail
    if cond:
        ok += 1
    else:
        fail += 1
        print("FAIL:", what)


d = tempfile.mkdtemp(prefix="svdb-py-")
db = sv.connect(d)
check(sv.connect(d) is db, "seconda connect riusa la prima")
check(sv.version().count(".") == 2, "versione")
db.run("CREATE DATABASE app; USE app")
db.execute("CREATE TABLE t (id INT AUTO_INCREMENT PRIMARY KEY, nome VARCHAR(20), n BIGINT, p DECIMAL(6,2), b BLOB)")
r = db.execute("INSERT INTO t (nome, n, p) VALUES (?, ?, ?)", ["anna", 9007199254740993, "12.50"])
check(r.rows_affected == 1 and r.last_insert_id == 1, "insert con parametri")
db.execute("INSERT INTO t (nome, n) VALUES (:nome, :n)", {"nome": "it's \"q\"", "n": -5})
r = db.execute("SELECT id, nome, n, p FROM t ORDER BY id")
check(r.columns == ["id", "nome", "n", "p"], "colonne %r" % r.columns)
check(r.rows[0][1] == "anna" and str(r.rows[0][2]) == "9007199254740993", "intero oltre 2^53 esatto %r" % r.rows[0])
check(r.rows[1][1] == "it's \"q\"", "apici nei parametri")
check(r.dicts()[1]["n"] == -5, "dicts")
# il database corrente resta tra le chiamate; la transazione anche
db.execute("BEGIN")
db.execute("DELETE FROM t")
db.execute("ROLLBACK")
check(db.execute("SELECT COUNT(*) FROM t").rows[0][0] == 2, "rollback tra chiamate")
# più statement, uno per Result; l'errore dice quale e la riga
res = db.run("SELECT 1; SELECT 2")
check(len(res) == 2 and res[1].rows[0][0] == 2, "due statement")
try:
    db.run("SELECT 1;\nSELECT * FROM nessuna")
    check(False, "errore atteso")
except sv.SegVaultError as e:
    check(e.statement == 1 and e.line == 2 and "nessuna" in str(e), "errore: %s st=%r line=%r" % (e, e.statement, e.line))
try:
    db.run("SELECT 1; SELECT 1 +* 2")
    check(False, "errore di sintassi atteso")
except sv.SegVaultError as e:
    # la colonna conta dall'inizio della riga dello script, non dello statement
    check(e.line == 1 and e.column == 21, "colonna: line=%r column=%r %s" % (e.line, e.column, e))
try:
    db.execute("SELECT ?", [1, 2])
    check(False, "troppi parametri")
except sv.SegVaultError as e:
    check("param" in str(e).lower(), "troppi parametri: %s" % e)
try:
    db.execute("SELECT 1", "non json")
    check(False, "parametri non validi")
except sv.SegVaultError:
    check(True, "")
check(db.execute("-- solo un commento") is None, "nessuno statement")
# 2000 righe in una transazione e indietro
db.execute("BEGIN")
for i in range(2000):
    db.execute("INSERT INTO t (nome, n) VALUES (?, ?)", ["r%d" % i, i])
db.execute("COMMIT")
check(db.execute("SELECT COUNT(*), SUM(n) FROM t WHERE nome LIKE 'r%'").rows[0] == [2000, 1999000], "2000 righe")
import subprocess  # noqa: E402
here = os.path.dirname(os.path.abspath(__file__))
busy = subprocess.run([sys.executable, "-I", "-c", "import sys; sys.path.insert(0, %r); import segvault_local as sv; sv.connect(%r)" % (here, d)],
                      capture_output=True, text=True, timeout=120)
check(busy.returncode != 0 and "already in use" in busy.stderr, "seconda istanza rifiutata: %r" % busy.stderr[-300:])
db.close()
try:
    sv.connect(d)
    check(False, "riapertura nello stesso processo")
except sv.SegVaultError as e:
    check("reopened" in str(e), "riapertura: %s" % e)
# riaperta da un altro processo: i dati sono su disco
code = ("import sys; sys.path.insert(0, %r); import segvault_local as sv; db = sv.connect(%r); "
        "print(db.execute('SELECT COUNT(*) FROM app.t').rows[0][0])") % (os.path.dirname(os.path.abspath(__file__)), d)
out = subprocess.run([sys.executable, "-I", "-c", code], capture_output=True, text=True, timeout=120)
check(out.stdout.strip() == "2002", "dati persistiti: %r %r" % (out.stdout, out.stderr[-300:]))
try:
    sv.Connection(sv._load(), "")
    check(False, "cartella vuota")
except sv.SegVaultError:
    check(True, "")
print("python embed: %d/%d" % (ok, ok + fail))
sys.exit(1 if fail else 0)
