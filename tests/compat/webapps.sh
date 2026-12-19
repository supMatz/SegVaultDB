#!/bin/sh
# P3.13: Adminer e phpMyAdmin contro segvault-server. Avvia il server con un token come password di root (con la sola
# password di root lo stesso utente del sistema entra senza, e Adminer rifiuta i server che accettano qualsiasi
# password), crea un database di prova con tabella, indice,
# vista, procedura, funzione e trigger, serve le due applicazioni con `php -S` e ne visita le pagine principali.
# Una pagina fallisce se risponde con un codice HTTP diverso da 200 / 302, se contiene un errore SQL o un errore PHP.
# Adminer: anche esportazione SQL e reimportazione in un altro database.
#   sh tests/compat/webapps.sh SERVER ADMINER.php PHPMYADMIN_DIR
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SERVER=$1; ADMINER=$(cd "$(dirname "$2")" && pwd)/$(basename "$2"); PMA=$(cd "$3" && pwd)
WORK=$(mktemp -d)
free_port() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }
wait_port() { for i in $(seq 100); do python3 -c "import socket; socket.create_connection(('127.0.0.1',$1),0.2)" 2>/dev/null && return 0; sleep 0.1; done; return 1; }
PORT=$(free_port); APORT=$(free_port); PPORT=$(free_port)
# mysqli può essere installato ma non attivo (php.ini di Arch): lo si carica qui
PHP="php -d error_reporting=E_ALL&~E_DEPRECATED -d display_errors=1 -d memory_limit=512M"
php -m | grep -qix mysqli || PHP="$PHP -d extension=mysqli"
mkdir -p "$WORK/data" "$WORK/tmp"
PW=$(python3 -c 'import secrets; print(secrets.token_hex(12))')
"$SERVER" --quiet -p 0 --mysql-port "$PORT" --token "$PW" "$WORK/data" > "$WORK/server.log" 2>&1 &
SPID=$!
APID=; PPID2=
trap 'kill $SPID $APID $PPID2 2>/dev/null; wait 2>/dev/null; [ -n "${KEEP:-}" ] && echo "kept $WORK" || rm -rf "$WORK"' EXIT
wait_port "$PORT" || { echo "server not started"; cat "$WORK/server.log"; exit 1; }

$PHP "$HERE/webapps_seed.php" "$PORT" "$PW" || { echo "seed failed"; exit 1; }

fail=0; pages=0
# check NOME FILE: il file contiene la risposta (intestazioni + corpo)
check() {
    pages=$((pages + 1))
    code=$(sed -n '1s/^HTTP\/[0-9.]* \([0-9]*\).*/\1/p' "$2")
    bad=
    case "$code" in 200|302|303) ;; *) bad="HTTP $code";; esac
    # errori PHP (display_errors) e messaggi di errore SQL delle due applicazioni
    err=$(grep -o -i -E "(Fatal error|Parse error|Uncaught [A-Za-z]+|<b>Warning</b>|<b>Notice</b>|Warning: [^<]{0,120}|class=.error.>[^<]{0,160}|class=\"alert alert-danger[^>]*>[^<]{0,40}<[^>]*>[^<]{0,160}|#[0-9]{4} - [^<]{0,160}|MySQL said[^<]{0,160}|Error in processing request[^<]{0,80})" "$2" | head -3)
    [ -n "$err" ] && bad="$bad $err"
    # pagina di login al posto della pagina chiesta: sessione persa o accesso rifiutato
    [ "$1" != "adminer login page" ] && grep -q -i -E "<title>Login|name=.auth\[password\]|pma_password" "$2" && bad="$bad login page"
    if [ -n "$bad" ]; then fail=1; echo "FAIL $1: $bad"; fi
}

# ---- Adminer ----
mkdir -p "$WORK/adminer"; cp "$ADMINER" "$WORK/adminer/index.php"
(cd "$WORK/adminer" && exec $PHP -d session.save_path="$WORK/tmp" -S 127.0.0.1:$APORT > "$WORK/adminer.log" 2>&1) &
APID=$!
wait_port "$APORT" || { echo "Adminer not started"; exit 1; }
A="http://127.0.0.1:$APORT/"
J="$WORK/a.cookies"
S="127.0.0.1:$PORT"
B="${A}?server=$S&username=root"
curl -s -i -c "$J" -b "$J" "$A" > "$WORK/p" ; check "adminer login page" "$WORK/p"
LTOKEN=$(sed -n "s/.*name=.token. value=.\([^'\"]*\).*/\1/p" "$WORK/p" | head -1)
curl -s -i -c "$J" -b "$J" --data-urlencode "token=$LTOKEN" --data-urlencode "auth[driver]=server" --data-urlencode "auth[server]=$S" \
     --data-urlencode "auth[username]=root" --data-urlencode "auth[password]=$PW" --data-urlencode "auth[db]=" "$A" > "$WORK/p"
check "adminer login" "$WORK/p"
grep -q -i "^location:" "$WORK/p" || { fail=1; echo "FAIL adminer login: no redirect (wrong password?)"; sed -n '/class=.error/p' "$WORK/p" | head -3; }
for q in "" "&db=shop" "&db=shop&table=items" "&db=shop&select=items" "&db=shop&select=items&order%5B0%5D=name" \
         "&db=shop&edit=items" "&db=shop&edit=items&where%5Bid%5D=1" "&db=shop&create=items" "&db=shop&indexes=items" \
         "&db=shop&foreign=items" "&db=shop&table=v_items" "&db=shop&select=v_items" "&db=shop&view=v_items" \
         "&db=shop&procedure=add_item" "&db=shop&function=item_count" "&db=shop&callf=item_count" "&db=shop&call=add_item" \
         "&db=shop&trigger=items&name=items_bi" "&db=shop&database=" "&db=shop&schema=" "&db=shop&sql=" \
         "&db=shop&dump=" "&db=shop&event=" "&privileges=" "&user=root&host=%25" "&processlist=" "&variables=" "&status=" \
         "&db=shop&search=1&where%5B0%5D%5Bval%5D=mouse" "&db=mysql" "&db=performance_schema" "&db=sys" \
         "&db=information_schema"; do
    curl -s -i -c "$J" -b "$J" "$B$q" > "$WORK/p"; check "adminer $q" "$WORK/p"
done
# comando SQL ed esportazione con il token del modulo
TOKEN=$(curl -s -c "$J" -b "$J" "$B&db=shop&sql=" | sed -n "s/.*name=.token. value=.\([^'\"]*\).*/\1/p" | head -1)
curl -s -i -c "$J" -b "$J" --data-urlencode "query=SELECT name, price*2 AS doppio FROM items ORDER BY id; SELECT item_count();" \
     --data-urlencode "limit=" --data-urlencode "token=$TOKEN" "$B&db=shop&sql=" > "$WORK/p"
check "adminer SQL command" "$WORK/p"
grep -q "doppio" "$WORK/p" || { fail=1; echo "FAIL adminer SQL command: no result"; }
curl -s -c "$J" -b "$J" --data "output=text&format=sql&db_style=&types=1&routines=1&events=1&table_style=DROP%2BCREATE&auto_increment=1&triggers=1&data_style=INSERT&tables%5B%5D=items&data%5B%5D=items&tables%5B%5D=v_items&token=$TOKEN" \
     "$B&db=shop&dump=" > "$WORK/dump.sql"
for w in "CREATE TABLE \`items\`" "INSERT INTO \`items\`" "CREATE PROCEDURE \`add_item\`" "CREATE FUNCTION \`item_count\`" \
         "CREATE TRIGGER \`items_bi\`" "v_items"; do
    pages=$((pages + 1))
    grep -q -F "$w" "$WORK/dump.sql" || { fail=1; echo "FAIL adminer export: missing $w"; }
done
$PHP "$HERE/webapps_seed.php" "$PORT" "$PW" import "$WORK/dump.sql" || fail=1

# ---- phpMyAdmin ----
mkdir -p "$WORK/pma"; cp -R "$PMA"/. "$WORK/pma/"
cat > "$WORK/pma/config.inc.php" <<EOF
<?php
\$cfg['blowfish_secret'] = '0123456789abcdef0123456789abcdef';
\$cfg['Servers'][1]['auth_type'] = 'config';
\$cfg['Servers'][1]['host'] = '127.0.0.1';
\$cfg['Servers'][1]['port'] = '$PORT';
\$cfg['Servers'][1]['user'] = 'root';
\$cfg['Servers'][1]['password'] = '$PW';
\$cfg['TempDir'] = '$WORK/tmp';
\$cfg['VersionCheck'] = false;
\$cfg['SendErrorReports'] = 'never';
EOF
(cd "$WORK/pma" && exec $PHP -d session.save_path="$WORK/tmp" -S 127.0.0.1:$PPORT > "$WORK/pma.log" 2>&1) &
PPID2=$!
wait_port "$PPORT" || { echo "phpMyAdmin not started"; exit 1; }
P="http://127.0.0.1:$PPORT/index.php?route="
K="$WORK/p.cookies"
for r in "/" "/server/databases" "/server/status" "/server/status/variables" "/server/variables" "/server/privileges" \
         "/server/engines" "/server/collations" "/server/plugins" "/server/sql" "/server/export" "/server/import" \
         "/database/structure&db=shop" "/database/sql&db=shop" "/database/search&db=shop" "/database/routines&db=shop" \
         "/database/triggers&db=shop" "/database/events&db=shop" "/database/operations&db=shop" "/database/export&db=shop" \
         "/database/import&db=shop" "/database/designer&db=shop" \
         "/table/structure&db=shop&table=items" "/sql&db=shop&table=items&pos=0" "/table/sql&db=shop&table=items" \
         "/table/search&db=shop&table=items" "/table/operations&db=shop&table=items" "/table/export&db=shop&table=items" \
         "/table/relation&db=shop&table=items" "/table/tracking&db=shop&table=items" "/table/change&db=shop&table=items" \
         "/table/structure&db=shop&table=v_items" "/sql&db=shop&table=v_items&pos=0" \
         "/database/structure&db=mysql" "/database/structure&db=performance_schema" "/database/structure&db=sys" \
         "/database/structure&db=information_schema"; do
    curl -s -i -c "$K" -b "$K" "$P$r" > "$WORK/p"; check "phpMyAdmin $r" "$WORK/p"
done
# l'export di phpMyAdmin (SQL completo con routine e trigger) per la reimportazione
# i campi sono quelli del modulo vero (php webapps_form.php), come li manderebbe il browser
curl -s -c "$K" -b "$K" "${P}/database/export&db=shop" > "$WORK/export.html"
FORM=$($PHP "$HERE/webapps_form.php" "$WORK/export.html" dump output_format=sendit) || fail=1
curl -s -c "$K" -b "$K" --data "$FORM" \
     "${P}/export" > "$WORK/pma.sql"
for w in "CREATE TABLE \`items\`" "INSERT INTO \`items\`" "CREATE PROCEDURE \`add_item\`" "CREATE FUNCTION \`item_count\`" "CREATE TRIGGER \`items_bi\`" "CREATE VIEW \`v_items\`"; do
    pages=$((pages + 1))
    grep -q -F "$w" "$WORK/pma.sql" || { fail=1; echo "FAIL phpMyAdmin export: missing $w"; }
done
$PHP "$HERE/webapps_seed.php" "$PORT" "$PW" import "$WORK/pma.sql" || fail=1

if [ $fail != 0 ]; then
    echo "--- server log ---"; tail -30 "$WORK/server.log"
    echo "--- php logs ---"; grep -i -E "error|warning" "$WORK/adminer.log" "$WORK/pma.log" | head -20
    echo "webapps: FAILED ($pages checks)"
else
    echo "OK webapps ($pages checks: Adminer and phpMyAdmin)"
fi
exit $fail
