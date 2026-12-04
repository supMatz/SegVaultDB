#!/bin/sh
# P4.23: "nessuna telemetria" verificata. Esegue le suite che avviano il server (HTTP, HTTPS / HTTP/2, MySQL, SMTP,
# PHP) con tests/netguard.c in LD_PRELOAD: ogni connessione o invio verso un indirizzo che non è loopback viene
# rifiutato e registrato. Fallisce se una suite fallisce o se il registro non è vuoto.
#   make test-offline
set -u
log="${TMPDIR:-/tmp}/sv_netguard.$$.log"
rm -f "$log"
cc -shared -fPIC -O1 -o libnetguard.so tests/netguard.c -ldl || exit 1
status=0
for t in test_server test_web test_mail test_redis test_tls test_h2 test_php test_sessions test_mysql; do
    [ -x "./$t" ] || { echo "check_offline: ./$t is missing (make $t)"; status=1; continue; }
    if ! SV_NETGUARD_LOG="$log" LD_PRELOAD="$PWD/libnetguard.so" "./$t" > /dev/null 2>&1; then
        echo "check_offline: $t failed under the network guard"
        status=1
    fi
done
if [ -s "$log" ]; then
    echo "check_offline: outbound traffic to non-loopback addresses:"
    sort "$log" | uniq -c
    status=1
fi
rm -f "$log"
[ $status -eq 0 ] && echo "OK: no connection left the machine (loopback and Unix sockets only)"
exit $status
