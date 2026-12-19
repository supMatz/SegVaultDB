#!/bin/sh
# B3: chiudere la finestra mentre gira uno statement lungo la toglie subito dallo schermo (prima restava ferma
# finché lo statement non finiva). Esegue con F5 un INSERT … SELECT da 9 milioni di righe, chiede quit e
# controlla che la finestra sparisca entro un secondo mentre il processo sta ancora finendo lo statement.
#   make test-close
set -u
[ -x ./segvault ] || { echo "check_close: ./segvault is missing (make)"; exit 1; }
run=""
if command -v xvfb-run > /dev/null 2>&1; then run="xvfb-run -a"
elif [ -n "${DISPLAY:-}" ]; then run=" "
else echo "check_close: no display and no xvfb-run: skipped"; exit 0
fi
cc -O1 -o xmapped tests/xmapped.c -lX11 || exit 1
g=$(mktemp -d)
mkdir -p "$g/ui" "$g/home" "$g/data"
{
    echo "CREATE DATABASE b3; USE b3;"
    echo "CREATE TABLE t (id INT PRIMARY KEY); CREATE TABLE u (id INT PRIMARY KEY, s VARCHAR(60));"
    i=1
    while [ $i -le 3000 ]; do echo "INSERT INTO t VALUES ($i);"; i=$((i + 1)); done
    echo "INSERT INTO u SELECT a.id * 10000 + b.id, 'abcdefghijabcdefghijabcdefghij' FROM t a, t b;"
} > "$g/data/session.sql"
printf 'wait 1000\nmode editor\nwait 300\nkey f5\nwait 1500\nquit\n' > "$g/ui/cmd"
# xmapped gira dentro lo stesso display: con xvfb-run lo avvia uno sh accanto all'app
HOME="$g/home" XDG_CONFIG_HOME="$g/home/.config" SEGVAULT_UI_SCRIPT="$g/ui" timeout 180 $run sh -c '
    ./segvault "$1/data" > "$1/out.log" 2>&1 & app=$!
    # prima la finestra deve essere comparsa, altrimenti "non visibile" non dimostrerebbe nulla
    seen=1; n=0; while [ $n -lt 100 ]; do ./xmapped $app 0 || { seen=0; break; }; sleep 0.1; n=$((n + 1)); done
    n=0; while [ ! -s "$1/ui/done" ] && [ $n -lt 1200 ]; do sleep 0.1; n=$((n + 1)); done
    ./xmapped $app 1000; hidden=$?
    kill -0 $app 2> /dev/null; alive=$?
    wait $app
    echo "$seen $hidden $alive" > "$1/result"' sh "$g"
status=0
read seen hidden alive < "$g/result" 2> /dev/null || { seen=9; hidden=9; alive=9; }
if ! grep -q '^ok' "$g/ui/done" 2> /dev/null; then
    echo "check_close: the GUI did not run its script"; status=1
elif [ "$seen" != 0 ]; then
    echo "check_close: the window never appeared"; status=1
elif [ "$hidden" != 0 ]; then
    echo "check_close: the window stayed on screen after quit while the statement was finishing"; status=1
elif [ "$alive" != 0 ]; then
    echo "check_close: the statement ended before the check, the test proves nothing (make it slower)"; status=1
fi
[ $status -eq 0 ] || tail -5 "$g/out.log"
rm -rf "$g" xmapped
[ $status -eq 0 ] && echo "OK: the window leaves the screen at once on close, the statement finishes behind it"
exit $status
