#!/bin/sh
# U2: un lettore di schermo (AT-SPI, come Orca) vede bottoni, schede e campi di testo di SegVault con il
# loro nome e può premere una scheda. Gira in un Xvfb e in un bus di sessione D-Bus suoi.
#   make test-a11y
set -u
[ -x ./segvault ] || { echo "check_a11y: ./segvault is missing (make full)"; exit 1; }
run=""
if command -v xvfb-run > /dev/null 2>&1; then run="xvfb-run -a"
elif [ -n "${DISPLAY:-}" ]; then run=" "
else echo "check_a11y: no display and no xvfb-run: skipped"; exit 0
fi
for c in dbus-run-session python3; do
    command -v $c > /dev/null 2>&1 || { echo "check_a11y: $c is missing: skipped"; exit 0; }
done
python3 -c 'import gi; gi.require_version("Atspi", "2.0")' 2> /dev/null || { echo "check_a11y: python3 gi Atspi is missing: skipped"; exit 0; }
g=$(mktemp -d)
mkdir -p "$g/ui" "$g/home" "$g/data"
# il lettore lavora mentre lo script aspetta: anche il wait deve servire le chiamate AT-SPI
printf 'wait 1000\nmode editor\nwait 60000\n' > "$g/ui/cmd"
HOME="$g/home" XDG_CONFIG_HOME="$g/home/.config" SEGVAULT_UI_SCRIPT="$g/ui" timeout 120 $run dbus-run-session -- sh -c '
    # il bus a11y di alcune distribuzioni (dbus-broker) chiede a systemd di avviare il registro: qui non c'\''è
    reg=""
    for r in /usr/libexec/at-spi2-registryd /usr/lib/at-spi2-registryd /usr/lib/at-spi2-core/at-spi2-registryd; do
        [ -x $r ] && { $r & reg=$!; sleep 1; break; }
    done
    ./segvault "$1/data" > "$1/out.log" 2>&1 & app=$!
    sleep 2
    python3 tests/check_a11y.py > "$1/py.log" 2>&1; echo $? > "$1/result"
    kill $app $reg 2> /dev/null; wait' sh "$g" 2> "$g/bus.log"
status=$(cat "$g/result" 2> /dev/null || echo 9)
[ "$status" = 0 ] || { tail -3 "$g/out.log"; grep -v Warning "$g/py.log" | tail -5; }
rm -rf "$g"
[ "$status" = 0 ] && echo "OK: SegVault is readable and usable through AT-SPI"
exit $([ "$status" = 0 ] && echo 0 || echo 1)
