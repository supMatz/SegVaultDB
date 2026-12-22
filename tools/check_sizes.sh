#!/bin/sh
# CR-M6: nessun file sorgente di src/ oltre MAX righe (predefinito 3 000) e nessuna funzione oltre FMAX righe
# (predefinito 300). Un file o una funzione così sono il segno che vanno divisi per responsabilità (vedi TODO.md, Regole);
# il controllo gira nella CI (make check-sizes). Si contano anche le funzioni oltre 150 righe (l'obiettivo di CR-M6),
# solo come numero.
#
# Eccezioni (funzione file): percorsi caldi con molto stato condiviso fra le fasi; dividerli bene vuol dire una struttura
# di contesto per l'esecuzione, che arriva con CR-M5 (ExecCtx al posto delle globali). Non aggiungerne altre.
EXCEPT="arm_exec:src/query/select.c plan_load:src/query/select.c lexer_tokenize:src/query/lexer.c"
MAX=${MAX:-3000}
FMAX=${FMAX:-300}
bad=0
for f in $(find src -name '*.c' -o -name '*.h' | sort); do
    n=$(wc -l < "$f")
    if [ "$n" -gt "$MAX" ]; then
        echo "$f: $n lines (limit $MAX): split it by responsibility (CR-M6)"
        bad=1
    fi
done
# funzioni: una riga a colonna 0 che inizia con un nome e finisce con ") {", fino alla prima "}" a colonna 0
long=$(for f in $(find src -name '*.c' | sort); do
    awk -v file="$f" '
        /^[A-Za-z_].*\)[ \t]*\{[ \t]*$/ && !/^(if|for|while|switch|else|typedef|struct|enum)[^A-Za-z0-9_]/ && !in_fn {
            in_fn = 1; start = NR; name = $0
            sub(/\(.*/, "", name); n = split(name, w, /[ \t*]+/); name = w[n]
            next
        }
        in_fn && /^\}/ { print NR - start + 1, name ":" file; in_fn = 0 }
    ' "$f"
done)
over150=$(printf '%s\n' "$long" | awk '$1 > 150' | grep -c .)
printf '%s\n' "$long" | awk -v max="$FMAX" '$1 > max' | while read -r len id; do
    case " $EXCEPT " in
        *" $id "*) ;;
        *) echo "${id#*:}: function ${id%%:*} has $len lines (limit $FMAX): split it (CR-M6)"; echo bad > .check_sizes_bad ;;
    esac
done
if [ -f .check_sizes_bad ]; then rm -f .check_sizes_bad; bad=1; fi
# S4: eseguibili Linux senza simboli entro la soglia della tabella in TODO.md (se sono già compilati)
for pair in segvault-server:2831155 segvault:4718592; do
    bin=${pair%%:*}; lim=${pair#*:}
    [ -f "$bin" ] && command -v strip >/dev/null || continue
    strip -o .check_sizes_bin "$bin" && sz=$(wc -c < .check_sizes_bin); rm -f .check_sizes_bin
    if [ "${sz:-0}" -gt "$lim" ]; then echo "$bin: $sz bytes stripped (limit $lim, TODO.md S4)"; bad=1; fi
done
# O2: eseguibili Windows senza simboli e zip della release (se ci sono: make windows, make dist)
WSTRIP=x86_64-w64-mingw32-strip
for pair in segvault-server.exe:2831155 segvault.exe:4718592; do
    bin=${pair%%:*}; lim=${pair#*:}
    [ -f "$bin" ] && command -v $WSTRIP >/dev/null || continue
    $WSTRIP -o .check_sizes_bin "$bin" && sz=$(wc -c < .check_sizes_bin); rm -f .check_sizes_bin
    if [ "${sz:-0}" -gt "$lim" ]; then echo "$bin: $sz bytes stripped (limit $lim, TODO.md O2)"; bad=1; fi
done
for z in dist/SegVault-*-windows-x86_64.zip; do
    [ -f "$z" ] || continue
    sz=$(wc -c < "$z")
    if [ "$sz" -gt 3774873 ]; then echo "$z: $sz bytes (limit 3774873 = 3.6 MB, TODO.md O2)"; bad=1; fi
done
[ "$bad" -eq 0 ] && echo "check-sizes: every file in src/ has at most $MAX lines, every function at most $FMAX (3 known exceptions); $over150 functions over 150 lines; executables within the size limits"
exit $bad
