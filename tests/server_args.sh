#!/bin/sh
# T2: opzioni di segvault-server: errori della riga di comando, --import con errori, --dump, avvio con siti e backup
set -u
BIN=${1:-./segvault-server}
T=$(mktemp -d)
trap 'kill $P 2>/dev/null; rm -rf "$T"' EXIT
P=
fail() { echo "FAIL: $*"; exit 1; }
# rc atteso, testo atteso su stderr, opzioni
expect() {
    want=$1; msg=$2; shift 2
    timeout 20 "$BIN" "$T/d" "$@" >/dev/null 2>"$T/err"; rc=$?
    [ $rc -eq "$want" ] && grep -q -- "$msg" "$T/err" || fail "$*: rc=$rc $(cat "$T/err")"
}
expect 2 'NAME=FOLDER' --site x
expect 2 'NAME=FOLDER' --site =a
expect 2 'VERSION=PATH' --php-version 8.3
expect 2 'NAME=VERSION' --site-php x
expect 2 'NAME=COMMAND' --site-proc x
expect 2 'add --static DIR' --php auto
expect 2 'site-php b: no --site' --site a="$T" --site-php b=8.3
expect 2 'site-proc b: no --site' --site a="$T" --site-proc b=ls
expect 2 'needs --backup-dir' --backup-every 5
expect 1 'OFF, NORMAL or FULL' --synchronous BAD
expect 2 'expected FILE:POS' --open -p 0 --replica-of 127.0.0.1:1 --replica-from x
"$BIN" --help | grep -q -- '--backup-keep N' || fail "--help"

# --import: oltre 100 errori se ne mostrano 100; senza --force si ferma al primo e dice da dove riprendere
{ echo "CREATE DATABASE app; USE app; CREATE TABLE t (id INT PRIMARY KEY);"
  i=0; while [ $i -lt 103 ]; do echo "INSERT INTO nope VALUES ($i);"; i=$((i+1)); done
  echo "INSERT INTO t VALUES (1),(2);"; } > "$T/a.sql"
timeout 60 "$BIN" "$T/d" --import "$T/a.sql" --force >/dev/null 2>"$T/err" || fail "import --force: $(tail -3 "$T/err")"
grep -q '\.\.\. 3 more errors' "$T/err" || fail "errors past 100 not summed up: $(tail -3 "$T/err")"
[ "$(grep -c "^import: .*nope" "$T/err")" -eq 100 ] || fail "not 100 error lines"
printf 'USE app;\nINSERT INTO t VALUES (3);\nINSERT INTO nope VALUES (1);\nINSERT INTO t VALUES (4);\n' > "$T/b.sql"
timeout 60 "$BIN" "$T/d" --import "$T/b.sql" >/dev/null 2>"$T/err" && fail "import without --force went past an error"
grep -q -- "--from-statement 3" "$T/err" || fail "no resume hint: $(cat "$T/err")"
# --dump
timeout 60 "$BIN" "$T/d" --dump app "$T/app.sql" 2>"$T/err" || fail "dump: $(cat "$T/err")"
grep -q 'dump of app: 1 tables, 3 rows' "$T/err" && grep -q 'INSERT INTO `t`' "$T/app.sql" || fail "dump: $(cat "$T/err")"
timeout 60 "$BIN" "$T/d" --dump nope "$T/x.sql" 2>"$T/err" && fail "dump of a missing database"
grep -q 'dump not written' "$T/err" || fail "dump error: $(cat "$T/err")"

# avvio: riepilogo con sito, backup pianificati; una seconda istanza sulla stessa porta non parte
mkdir "$T/w"
"$BIN" "$T/d" --open -p 0 -q --site shop="$T/w" --backup-dir "$T/bk" --backup-keep 2 > "$T/out" 2>&1 &
P=$!
i=0; while [ $i -lt 100 ] && ! grep -q 'backups:' "$T/out"; do sleep 0.1; i=$((i+1)); done
grep -q "site:     http://shop.localhost:[0-9]*/  -> $T/w" "$T/out" || fail "site line: $(cat "$T/out")"
grep -q "backups:  every 60 min in $T/bk (last 2 kept)" "$T/out" || fail "backup line: $(cat "$T/out")"
[ -d "$T/bk" ] || fail "backup folder not made"
port=$(sed -n 's|.*API:      http://127.0.0.1:\([0-9]*\)/.*|\1|p' "$T/out")
[ -n "$port" ] || fail "no port: $(cat "$T/out")"
timeout 20 "$BIN" "$T/d2" --open -p "$port" >/dev/null 2>"$T/err" && fail "second server on a busy port"
[ -s "$T/err" ] || fail "busy port: no message"
kill $P; wait $P 2>/dev/null; P=
echo "server_args: ok"
