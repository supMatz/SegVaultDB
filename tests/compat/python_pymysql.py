# P3.13: Python + PyMySQL (e mysql-connector-python, se c'è) contro il protocollo MySQL di SegVault.
# Uso: python3 python_pymysql.py PORTA
import datetime, decimal, os, sys

port = int(sys.argv[1]) if len(sys.argv) > 1 else 3306
pw = os.environ.get("SV_PASSWORD", "")
checks = failed = 0


def check(ok, what, extra=""):
    global checks, failed
    checks += 1
    if not ok:
        failed += 1
        print(f"FAIL {drv}: {what} {extra}")


def scenario(conn, dup_errno, prepared_kw):
    cur = conn.cursor(**prepared_kw)
    cur.execute("DROP DATABASE IF EXISTS compat_py")
    cur.execute("CREATE DATABASE compat_py")
    cur.execute("USE compat_py")
    cur.execute("CREATE TABLE t (id INT AUTO_INCREMENT PRIMARY KEY, name VARCHAR(50) UNIQUE, price DECIMAL(10,2), "
                "created DATETIME, data BLOB, flag TINYINT(1), n BIGINT)")
    blob = bytes([0, 1, 2, 255, 254, 0])
    cur.execute("INSERT INTO t (name, price, created, data, flag, n) VALUES (%s, %s, %s, %s, %s, %s)",
                ("caffè ☕", decimal.Decimal("12.50"), datetime.datetime(2026, 12, 4, 10, 20, 30), blob, 1, 9007199254740993))
    check(cur.lastrowid == 1 and cur.rowcount == 1, "lastrowid / rowcount", f"{cur.lastrowid} {cur.rowcount}")
    cur.execute("INSERT INTO t (name, price, created, data, flag, n) VALUES (%s, %s, %s, %s, %s, %s)", ("nullo", None, None, None, None, None))
    conn.commit()
    cur.execute("SELECT name, price, created, data, flag, n FROM t WHERE id = %s", (1,))
    name, price, created, data, flag, n = cur.fetchone()
    check(name == "caffè ☕", "Unicode text", repr(name))
    check(price == decimal.Decimal("12.50"), "DECIMAL", repr(price))
    check(created == datetime.datetime(2026, 12, 4, 10, 20, 30), "DATETIME", repr(created))
    check(bytes(data) == blob, "BLOB bytes", repr(data))
    check(flag == 1, "TINYINT(1)", repr(flag))
    check(n == 9007199254740993, "BIGINT beyond 2^53", repr(n))
    cur.execute("SELECT price, created, data, n FROM t WHERE id = %s", (2,))
    check(cur.fetchone() == (None, None, None, None), "NULLs")
    try:
        cur.execute("INSERT INTO t (name) VALUES (%s)", ("nullo",))
        check(False, "duplicate key must fail")
    except Exception as e:  # noqa: BLE001
        check(dup_errno(e) == 1062, "duplicate key error 1062", repr(e))
    conn.rollback()
    cur.execute("INSERT INTO t (name) VALUES (%s)", ("annullata",))
    conn.rollback()
    cur.execute("SELECT COUNT(*) FROM t")
    check(cur.fetchone()[0] == 2, "ROLLBACK")
    cur.execute("INSERT INTO t (name) VALUES (%s)", ("confermata",))
    conn.commit()
    cur.execute("SELECT COUNT(*) FROM t")
    check(cur.fetchone()[0] == 3, "COMMIT")
    cur.executemany("INSERT INTO t (name, n) VALUES (%s, %s)", [(f"r{i}", i) for i in range(50)])
    conn.commit()
    cur.execute("SELECT SUM(n) FROM t WHERE name LIKE %s", ("r%",))
    check(int(cur.fetchone()[0]) == 1225, "executemany")
    cur.execute("DROP DATABASE compat_py")
    conn.commit()
    cur.close()
    conn.close()


try:
    import pymysql
    drv = "PyMySQL"
    scenario(pymysql.connect(host="127.0.0.1", port=port, user="root", password=pw, charset="utf8mb4"),
             lambda e: e.args[0] if e.args else None, {})
    print(f"OK PyMySQL: {checks} checks" if not failed else f"PyMySQL: {failed} FAILED")
except ImportError:
    print("(PyMySQL not installed: skipped)")

before = failed
try:
    import mysql.connector
    drv = "mysql-connector-python"
    c0 = checks
    scenario(mysql.connector.connect(host="127.0.0.1", port=port, user="root", password=pw, charset="utf8mb4"),
             lambda e: getattr(e, "errno", None), {"prepared": True})
    print(f"OK mysql-connector-python: {checks - c0} checks" if failed == before else f"mysql-connector-python: {failed - before} FAILED")
except ImportError:
    print("(mysql-connector-python not installed: skipped)")

try:
    import sqlalchemy as sa
    drv = "SQLAlchemy"
    e = sa.create_engine(f"mysql+pymysql://root:{pw}@127.0.0.1:{port}/", future=True)
    with e.begin() as cx:
        cx.execute(sa.text("DROP DATABASE IF EXISTS compat_orm"))
        cx.execute(sa.text("CREATE DATABASE compat_orm"))
    e = sa.create_engine(f"mysql+pymysql://root:{pw}@127.0.0.1:{port}/compat_orm", future=True)
    md = sa.MetaData()
    items = sa.Table("items", md, sa.Column("id", sa.Integer, primary_key=True), sa.Column("name", sa.String(40), nullable=False),
                     sa.Column("qty", sa.Integer, server_default="0"))
    md.create_all(e)
    with e.begin() as cx:
        cx.execute(items.insert(), [{"name": "a", "qty": 2}, {"name": "b", "qty": 5}])
    with e.connect() as cx:
        total = cx.execute(sa.select(sa.func.sum(items.c.qty)).where(items.c.name.in_(["a", "b"]))).scalar()
        check(int(total) == 7, "SQLAlchemy Core: create_all, insert, select", repr(total))
        insp = sa.inspect(e)
        check([c["name"] for c in insp.get_columns("items")] == ["id", "name", "qty"], "SQLAlchemy reflection", repr(insp.get_columns("items")))
    with e.begin() as cx:
        cx.execute(sa.text("DROP DATABASE compat_orm"))
    print("OK SQLAlchemy" if not failed else "SQLAlchemy: see FAIL lines")
except ImportError:
    print("(SQLAlchemy not installed: skipped)")

print(f"python drivers: {failed} of {checks} checks FAILED" if failed else f"OK python drivers: {checks} checks")
sys.exit(1 if failed else 0)
