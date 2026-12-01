#!/bin/bash
# P3.14: lo stesso bench sul protocollo MySQL contro segvault-server e MariaDB (make bench-wire).
#   MARIADB_DIR: MariaDB estratto da un archivio binario (es. mariadb-10.11.10-linux-systemd-x86_64, la linea di XAMPP)
#   MARIADB_LIBS: cartella con librerie mancanti al sistema (es. una libcrypt.so.1 di compatibilità), facoltativa
#   BENCH_DIR: dove mettere i dati (un disco vero: gli fsync contano), SECS: secondi per scenario
# Durabilità uguale: SegVault synchronous = FULL, MariaDB innodb_flush_log_at_trx_commit = 1 (il default).
# MariaDB parte con le sue impostazioni predefinite (buffer pool 128 MB) e senza tabelle dei permessi (solo bench).
set -e
BENCH_DIR=${BENCH_DIR:-$(pwd)/build-bench}
SECS=${SECS:-3}
ROWS=${ROWS:-100000}
CACHE_MB=${CACHE_MB:-512}                 # cache delle pagine di entrambi (SegVault --cache-size, InnoDB buffer pool)
OUT=${OUT:-}
mkdir -p "$BENCH_DIR"
SVD="$BENCH_DIR/wire-sv"; MDD="$BENCH_DIR/wire-maria"
rm -rf "$SVD" "$MDD"; mkdir -p "$SVD" "$MDD"
SVPORT=${SVPORT:-23306}; MPORT=${MPORT:-23307}

./segvault-server --quiet --port 0 --mysql-port "$SVPORT" --synchronous FULL --cache-size "$CACHE_MB" "$SVD" > "$SVD/server.log" 2>&1 &
SVPID=$!
MPID=""
cleanup() { kill $SVPID 2>/dev/null || true; [ -n "$MPID" ] && kill $MPID 2>/dev/null || true; wait 2>/dev/null || true; }
trap cleanup EXIT INT TERM

if [ -n "$MARIADB_DIR" ] && [ -x "$MARIADB_DIR/bin/mariadbd" ]; then
    export LD_LIBRARY_PATH="${MARIADB_LIBS:+$MARIADB_LIBS:}$LD_LIBRARY_PATH"
    "$MARIADB_DIR/scripts/mariadb-install-db" --no-defaults --basedir="$MARIADB_DIR" --datadir="$MDD" \
        --auth-root-authentication-method=normal > "$MDD/install.log" 2>&1
    "$MARIADB_DIR/bin/mariadbd" --no-defaults --basedir="$MARIADB_DIR" --datadir="$MDD" --port="$MPORT" \
        --bind-address=127.0.0.1 --socket="$MDD/mysql.sock" --skip-grant-tables --innodb-flush-log-at-trx-commit=1 --innodb-buffer-pool-size="${CACHE_MB}M" \
        --log-error="$MDD/error.log" --pid-file="$MDD/mariadb.pid" &
    MPID=$!
else
    echo "(MARIADB_DIR not set or without bin/mariadbd: SegVault only)" >&2
fi

wait_port() { i=0; while ! (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; do i=$((i+1)); [ $i -gt 300 ] && return 1; sleep 0.1; done; }
wait_port "$SVPORT"
./bench_wire "$SVPORT" segvault "$SECS" --rows "$ROWS" ${OUT:+--json}
echo "segvault   memory (RSS)            $(ps -o rss= -p $SVPID) KB"
du -sk "$SVD" | awk '{print "segvault   data on disk            " $1 " KB"}'
if [ -n "$MPID" ]; then
    wait_port "$MPORT"
    ./bench_wire "$MPORT" mariadb "$SECS" --rows "$ROWS" ${OUT:+--json}
    echo "mariadb    memory (RSS)            $(ps -o rss= -p $MPID) KB"
    du -sk "$MDD" | awk '{print "mariadb    data on disk            " $1 " KB"}'
fi
