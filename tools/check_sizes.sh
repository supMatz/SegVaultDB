#!/bin/sh
# CR-M6: nessun file sorgente di src/ oltre MAX righe (predefinito 3 000). Un file così è il segno che va diviso per
# responsabilità (vedi TODO.md, CR-M6); il controllo gira nella CI (make check-sizes).
MAX=${MAX:-3000}
bad=0
for f in $(find src -name '*.c' -o -name '*.h' | sort); do
    n=$(wc -l < "$f")
    if [ "$n" -gt "$MAX" ]; then
        echo "$f: $n lines (limit $MAX): split it by responsibility (CR-M6)"
        bad=1
    fi
done
[ "$bad" -eq 0 ] && echo "check-sizes: every file in src/ has at most $MAX lines"
exit $bad
