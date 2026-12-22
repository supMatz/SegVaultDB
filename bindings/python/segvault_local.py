"""SegVault in-process (EC1): il motore dentro il processo Python, senza server, come sqlite3.

    import segvault_local as sv
    db = sv.connect("/percorso/dati")          # una sola connessione per processo
    db.execute("CREATE TABLE t (id INT PRIMARY KEY, nome VARCHAR(20))")
    db.execute("INSERT INTO t VALUES (?, ?)", [1, "anna"])
    print(db.execute("SELECT * FROM t").rows)  # [[1, 'anna']]

La libreria si cerca in $SEGVAULT_LIB, poi accanto a questo file, poi come "libsegvault.so" nei percorsi del sistema.
Ogni chiamata restituisce lo stesso JSON della /query HTTP; un errore diventa SegVaultError.
"""
import ctypes
import json
import os

__all__ = ["connect", "Connection", "Result", "SegVaultError"]


class SegVaultError(Exception):
    def __init__(self, message, statement=None, line=None, column=None):
        super().__init__(message)
        self.statement, self.line, self.column = statement, line, column


class Result:
    """Un risultato: columns/rows per una SELECT, rows_affected/last_insert_id per il resto."""

    def __init__(self, page):
        self.columns = [c["name"] for c in page.get("columns", [])]
        self.types = [c["type"] for c in page.get("columns", [])]
        self.rows = page.get("rows", [])
        self.rows_affected = page.get("rows_affected", 0)
        self.last_insert_id = page.get("last_insert_id", 0)

    def dicts(self):
        return [dict(zip(self.columns, r)) for r in self.rows]


def _load():
    here = os.path.dirname(os.path.abspath(__file__))
    for p in (os.environ.get("SEGVAULT_LIB"), os.path.join(here, "libsegvault.so"), "libsegvault.so"):
        if not p:
            continue
        try:
            lib = ctypes.CDLL(p)
        except OSError:
            continue
        lib.svdb_open.argtypes, lib.svdb_open.restype = [ctypes.c_char_p], ctypes.c_int
        lib.svdb_errmsg.argtypes, lib.svdb_errmsg.restype = [], ctypes.c_char_p
        lib.svdb_query.argtypes, lib.svdb_query.restype = [ctypes.c_char_p, ctypes.c_char_p], ctypes.c_void_p
        lib.svdb_free.argtypes, lib.svdb_free.restype = [ctypes.c_void_p], None
        lib.svdb_close.argtypes, lib.svdb_close.restype = [], None
        lib.svdb_version.argtypes, lib.svdb_version.restype = [], ctypes.c_char_p
        return lib
    raise SegVaultError("libsegvault.so not found (set SEGVAULT_LIB)")


class Connection:
    def __init__(self, lib, directory):
        self._lib = lib
        if lib.svdb_open(os.fsencode(directory)) != 0:
            raise SegVaultError(lib.svdb_errmsg().decode("utf-8", "replace"))
        self._open = True

    def run(self, sql, params=None):
        """Esegue uno o più statement; restituisce un Result per ciascuno."""
        if not self._open:
            raise SegVaultError("connection closed")
        p = None if params is None else json.dumps(params).encode()
        raw = self._lib.svdb_query(sql.encode(), p)
        if not raw:
            raise SegVaultError("out of memory")
        try:
            out = json.loads(ctypes.string_at(raw).decode("utf-8", "replace"))
        finally:
            self._lib.svdb_free(raw)
        if not out["ok"]:
            e = out["error"]
            raise SegVaultError(e["message"], e.get("statement"), e.get("line"), e.get("column"))
        return [Result(r) for r in out["results"]]

    def execute(self, sql, params=None):
        """Come run, ma restituisce solo l'ultimo risultato (None se non c'era nessuno statement)."""
        res = self.run(sql, params)
        return res[-1] if res else None

    def close(self):
        if self._open:
            self._lib.svdb_close()
            self._open = False

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


_conn = None


def connect(directory):
    global _conn
    # shortcut: il motore è un singleton di processo; una seconda connect riusa la prima finché non si chiude
    if _conn is not None and _conn._open:
        return _conn
    _conn = Connection(_load(), directory)
    return _conn


def version():
    return _load().svdb_version().decode()
