#!/bin/sh
# PD2: segvault-server --verify-backup DIR controlla un backup su una copia: 0 integro, 1 problemi, 2 non si apre
set -u
BIN=${1:-./segvault-server}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
cat > "$T/a.sql" <<SQL
CREATE DATABASE app; USE app;
CREATE TABLE t (id INT PRIMARY KEY, s VARCHAR(200) NOT NULL);
INSERT INTO t VALUES (1,'a'),(2,'b'),(3,'c');
CREATE TABLE u (id INT PRIMARY KEY, t_id INT, FOREIGN KEY (t_id) REFERENCES t(id));
INSERT INTO u VALUES (1,1),(2,3);
BACKUP TO '$T/bk';
SQL
timeout 30 "$BIN" "$T/d" --import "$T/a.sql" >/dev/null 2>&1 || fail "import"
before=$(cd "$T/bk" && cat * | cksum)
out=$(TMPDIR="$T" timeout 30 "$BIN" --verify-backup "$T/bk" 2>&1); rc=$?
[ $rc -eq 0 ] || fail "intact backup: rc=$rc $out"
echo "$out" | grep -q 'app.u: status: OK (2 rows)' || fail "no line for app.u: $out"
[ "$(cd "$T/bk" && cat * | cksum)" = "$before" ] || fail "the backup was changed"
ls "$T" | grep -q segvault-verify && fail "temporary copy left in $T"
cp -r "$T/bk" "$T/c"
python3 -c "import sys; f=open(sys.argv[1],'r+b'); f.seek(2*4096+100); f.write(b'\xab'*2000)" "$T/c/segvault.db"
out=$(TMPDIR="$T" timeout 30 "$BIN" --verify-backup "$T/c" 2>&1); rc=$?
[ $rc -eq 1 ] || fail "damaged page: rc=$rc $out"
echo "$out" | grep -q 'app.u: error' || fail "damaged page not reported: $out"
mkdir "$T/empty"
TMPDIR="$T" timeout 30 "$BIN" --verify-backup "$T/empty" >/dev/null 2>&1; rc=$?
[ $rc -eq 2 ] || fail "not a backup: rc=$rc"
echo "OK: backup verification checks passed"
