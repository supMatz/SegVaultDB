#!/bin/sh
# P3.13: i client MySQL veri contro segvault-server. Avvia un server su una porta libera con una cartella dei dati
# temporanea, prova i client presenti e lo ferma. COMPAT_REQUIRE=1 (CI): un client mancante è un errore.
#   sh tests/compat/run.sh [./segvault-server]
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SERVER=${1:-./segvault-server}
DATA=$(mktemp -d)
PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
RPORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
"$SERVER" --open --quiet -p 0 --mysql-port "$PORT" --redis-port "$RPORT" "$DATA" > "$DATA/server.log" 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null; wait $PID 2>/dev/null; rm -rf "$DATA"' EXIT
for i in $(seq 50); do python3 -c "import socket; socket.create_connection(('127.0.0.1',$PORT),0.2)" 2>/dev/null && break; sleep 0.1; done
fail=0
missing() { echo "($1 not available: skipped)"; [ "${COMPAT_REQUIRE:-0}" = 1 ] && fail=1; return 0; }
if command -v node >/dev/null && [ -d "$HERE/node_modules/mysql2" ]; then node "$HERE/node_mysql2.mjs" "$PORT" || fail=1; else missing "Node mysql2 (npm install in tests/compat)"; fi
if python3 -c 'import pymysql' 2>/dev/null; then python3 "$HERE/python_pymysql.py" "$PORT" || fail=1; else missing "PyMySQL"; fi
if command -v php >/dev/null && php -m | grep -qi pdo_mysql; then php "$HERE/php_pdo.php" "$PORT" || fail=1; else missing "PHP pdo_mysql"; fi
if python3 -c 'import redis' 2>/dev/null; then python3 "$HERE/python_redis.py" "$RPORT" || fail=1; else missing "Python redis"; fi
if command -v php >/dev/null && php -m | grep -qix redis; then php "$HERE/php_redis.php" "$RPORT" || fail=1; else missing "PHP redis (phpredis)"; fi
# JDBC: i jar in COMPAT_JARS (la CI li scarica con gli hash fissati nel workflow)
for drv in mysql mariadb; do
    jar=$(ls "${COMPAT_JARS:-/nonexistent}"/*"$drv"*.jar 2>/dev/null | head -1)
    if command -v java >/dev/null && [ -n "$jar" ]; then java -cp "$jar" "$HERE/Jdbc.java" "$PORT" "$drv" || fail=1; else missing "Java + $drv JDBC driver"; fi
done
if { command -v mysql || command -v mariadb; } >/dev/null && { command -v mysqldump || command -v mariadb-dump; } >/dev/null; then
    (cd "$DATA" && sh "$HERE/mysql_cli.sh" "$PORT") || fail=1
else missing "mysql client + mysqldump"; fi
[ $fail = 0 ] || { echo "--- server log ---"; tail -40 "$DATA/server.log"; }
[ $fail = 0 ] && echo "OK compat" || echo "compat: FAILED"
exit $fail
