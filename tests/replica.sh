#!/bin/sh
# PD1: --replica-of. Un sorgente con il binlog e una replica: righe, trigger, cascate, tabella senza chiave,
# DDL, transazioni annullate; poi il sorgente riparte (file del binlog nuovo) e la replica pure (replica.pos)
set -u
BIN=${1:-./segvault-server}
T=$(mktemp -d)
SP=; RP=
trap 'kill $SP $RP 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
fail() { echo "FAIL: $*"; echo "--- replica log"; cat "$T/r.log"; exit 1; }
ports=$(python3 -c "
import socket
s=[socket.socket() for _ in range(4)]
[x.bind(('127.0.0.1',0)) for x in s]
print(' '.join(str(x.getsockname()[1]) for x in s))")
set -- $ports
HS=$1 MS=$2 HR=$3 MR=$4
q() {   # q PORTA SQL [DB]: il JSON della risposta senza i tempi
    curl -s -X POST "http://127.0.0.1:$1/api/v1/query" -H 'Content-Type: application/json' --data-binary \
      "$(python3 -c 'import json,sys; d={"sql":sys.argv[1]}; d.update({"database":sys.argv[2]} if sys.argv[2] else {}); print(json.dumps(d))' "$2" "${3-app}")" |
      sed 's/"time_ms":[0-9.e-]*//g'
}
up() { i=0; until curl -s "http://127.0.0.1:$1/api/v1/health" >/dev/null; do i=$((i+1)); [ $i -gt 100 ] && fail "port $1 not up"; sleep 0.1; done; }
start_s() { "$BIN" --open -q -p $HS --mysql-port $MS "$T/s" >>"$T/s.log" 2>&1 & SP=$!; up $HS; }
start_r() { SEGVAULT_REPLICA_PASSWORD=x "$BIN" --open -q -p $HR --mysql-port $MR --replica-of 127.0.0.1:$MS "$T/r" >>"$T/r.log" 2>&1 & RP=$!; up $HR; }
same() {   # same TABELLA...: attende fino a 20 s che la replica abbia le stesse righe
    for t in "$@"; do
        i=0
        until [ "$(q $HS "SELECT * FROM $t ORDER BY 1, 2")" = "$(q $HR "SELECT * FROM $t ORDER BY 1, 2")" ]; do
            i=$((i+1)); [ $i -gt 200 ] && fail "$t differs: $(q $HS "SELECT * FROM $t ORDER BY 1, 2") vs $(q $HR "SELECT * FROM $t ORDER BY 1, 2")"
            sleep 0.1
        done
    done
}
ok() { r=$(q "$@"); echo "$r" | grep -q '^{"ok":true' || fail "$2: $r"; }
start_s
ok $HS "SET GLOBAL log_bin = ON" ""
ok $HS "CREATE DATABASE app" ""
start_r
ok $HS "CREATE TABLE p (id INT PRIMARY KEY, v VARCHAR(20)); CREATE TABLE c (id INT PRIMARY KEY, pid INT, FOREIGN KEY (pid) REFERENCES p(id) ON DELETE CASCADE); CREATE TABLE nk (a INT, b VARCHAR(10)); CREATE TABLE logt (id INT AUTO_INCREMENT PRIMARY KEY, msg VARCHAR(40)); CREATE TRIGGER tr AFTER INSERT ON p FOR EACH ROW INSERT INTO logt (msg) VALUES (CONCAT('ins ', NEW.id))"
ok $HS "INSERT INTO p VALUES (1,'a'),(2,'b'),(3,'c'); INSERT INTO c VALUES (10,1),(11,1),(12,2); INSERT INTO nk VALUES (1,'x'),(1,'x'),(2,'y')"
ok $HS "UPDATE p SET v='bb' WHERE id=2; DELETE FROM p WHERE id=1; DELETE FROM nk WHERE a=1 LIMIT 1; UPDATE nk SET b='z' WHERE a=2"
ok $HS "BEGIN; INSERT INTO p VALUES (4,'d'); UPDATE p SET v='dd' WHERE id=4; COMMIT"
ok $HS "BEGIN; INSERT INTO p VALUES (5,'e'); ROLLBACK"
same p c nk logt                                 # logt uguale: il trigger non è girato due volte
kill $SP; wait $SP; start_s                       # il sorgente riparte: binlog.000002, senza ROTATE in coda al primo
ok $HS "INSERT INTO p VALUES (6,'f'); ALTER TABLE p ADD COLUMN w INT DEFAULT 7; UPDATE p SET w=9 WHERE id=6"
same p logt
kill $RP; wait $RP; RP=
grep -q '^binlog.000002$' "$T/r/replica.pos" || fail "replica.pos: $(cat "$T/r/replica.pos")"
ok $HS "INSERT INTO p (id, v) VALUES (7,'g')"
start_r
same p
grep -q 'replica: connected to' "$T/r.log" || fail "no connected line"
echo "replica: OK"
