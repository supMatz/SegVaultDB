#!/usr/bin/env bash
# PD6: secret da variabili d'ambiente e da file (Docker / Kubernetes), probe, arresto pulito su SIGTERM.
# Uso: tests/container_env.sh [./segvault-server]
set -u
SRV=${1:-./segvault-server}
T=$(mktemp -d)
trap 'kill $PID 2>/dev/null; rm -rf "$T"' EXIT
PID=
fail() { echo "FAIL: $*"; [ -f "$T/log" ] && cat "$T/log"; exit 1; }
port() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }
code() { curl -s -o "$T/body" -w '%{http_code}' -H 'Content-Type: application/json' "$@"; }
start() {   # start PORT DIR, con l'ambiente già impostato da chi chiama
    "$SRV" -b 0.0.0.0 -p "$1" "$2" > "$T/log" 2>&1 &
    PID=$!
    for _ in $(seq 100); do
        [ "$(code "http://127.0.0.1:$1/api/v1/readyz")" = 200 ] && return 0
        kill -0 $PID 2>/dev/null || fail "server exited at start"
        sleep 0.1
    done
    fail "readyz never 200"
}
stop() { kill -TERM $PID; wait $PID; local rc=$?; PID=; [ $rc = 0 ] || fail "exit $rc after SIGTERM"; }
Q='{"sql":"SELECT 1"}'

# password di root da file: niente token, ascolta sulla rete, nessun root-password scritto
printf 's3cret-pw\n' > "$T/pw"
P=$(port)
# nel container il client non è mai lo stesso utente del server: lo si finge con un altro proprietario
SEGVAULT_TEST_OWNER_UID=99999 SEGVAULT_ROOT_PASSWORD_FILE="$T/pw" start "$P" "$T/d1"
grep -q 'password from SEGVAULT_ROOT_PASSWORD' "$T/log" || fail "no root line"
[ "$(code -X POST -d "$Q" "http://127.0.0.1:$P/api/v1/query")" = 401 ] || fail "query without password"
[ "$(code -X POST -H 'Authorization: Bearer s3cret-pw' -d "$Q" "http://127.0.0.1:$P/api/v1/query")" = 200 ] ||
    fail "query with the root password: $(cat "$T/body")"
[ "$(code "http://127.0.0.1:$P/api/v1/healthz")" = 200 ] || fail "healthz"
stop
[ -e "$T/d1/root-password" ] && fail "root-password written"

# da un altro computer (nel container il client arriva dal bridge): la password sempre, anche se l'utente è lo stesso
IP=$(python3 -c 'import socket; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.connect(("10.255.255.255",1)); print(s.getsockname()[0])' 2>/dev/null)
if [ -n "$IP" ] && [ "${IP#127.}" = "$IP" ]; then
    P=$(port)
    SEGVAULT_ROOT_PASSWORD_FILE="$T/pw" start "$P" "$T/d1"
    [ "$(code -X POST -d "$Q" "http://$IP:$P/api/v1/query")" = 401 ] || fail "query from $IP without password"
    [ "$(code -X POST -H 'Authorization: Bearer s3cret-pw' -d "$Q" "http://$IP:$P/api/v1/query")" = 200 ] ||
        fail "query from $IP with the password"
    stop
else
    echo "skip: no non-loopback address"
fi

# token da file
printf 'tok-from-file' > "$T/tok"
P=$(port)
SEGVAULT_TOKEN_FILE="$T/tok" start "$P" "$T/d2"
[ "$(code -X POST -H 'Authorization: Bearer tok-from-file' -d "$Q" "http://127.0.0.1:$P/api/v1/query")" = 200 ] ||
    fail "query with the token file"
[ "$(code -X POST -H 'Authorization: Bearer wrong' -d "$Q" "http://127.0.0.1:$P/api/v1/query")" = 401 ] || fail "wrong token"
stop

# file del secret che manca: esce con 2, mai in modalità aperta
SEGVAULT_TOKEN_FILE="$T/missing" timeout 10 "$SRV" -b 0.0.0.0 -p 0 "$T/d3" > "$T/log" 2>&1
[ $? = 2 ] && grep -q 'cannot read SEGVAULT_TOKEN' "$T/log" || fail "missing token file"
SEGVAULT_ROOT_PASSWORD_FILE="$T/missing" timeout 10 "$SRV" -p 0 "$T/d3" > "$T/log" 2>&1
[ $? = 2 ] || fail "missing root password file"
# sulla rete senza nessun secret: rifiuta come prima
timeout 10 "$SRV" -b 0.0.0.0 -p 0 "$T/d3" > "$T/log" 2>&1
[ $? = 2 ] || fail "network without a secret"
echo "OK: container environment checks passed"
